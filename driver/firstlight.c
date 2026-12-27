// SPDX-License-Identifier: GPL-2.0-only
/*
 * First Light camera: V4L2 capture driver.
 *
 * The chip has a queue of empty buffers and a queue of finished ones, and fills them without help. This driver keeps
 * the first queue full, gives finished pictures to whoever is watching, and copes when something goes wrong:
 *
 *   - a picture with missing or refused bytes goes out marked as an error, never as a good one
 *   - an interrupt that never came is noticed by a watchdog, which looks in the finished queue itself
 *   - a buffer is only given back once the chip says that no write to it is still on its way
 *   - the device can be unplugged while programs still have it open
 *
 * docs/CHIP.md in the First Light repository describes the registers.
 */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>

#define REG_ID			0x00
#define  FL_ID			0x464c434d
#define REG_CTRL		0x08
#define  CTRL_ENABLE		BIT(0)
#define  CTRL_PATTERN		BIT(1)
#define  CTRL_RESTART		BIT(31)
#define REG_STATUS		0x0c
#define  STATUS_BUSY		BIT(0)
#define  STATUS_ROOM		GENMASK(6, 4)
#define REG_IRQ_STATUS		0x10
#define REG_IRQ_ENABLE		0x14
#define  IRQ_DONE		BIT(0)
#define  IRQ_START		BIT(1)
#define  IRQ_DROPPED		BIT(2)
#define REG_SIZE		0x18
#define REG_STRIDE		0x1c
#define REG_Y_LO		0x20
#define REG_Y_HI		0x24
#define REG_C_LO		0x28
#define REG_C_HI		0x2c
#define REG_PUSH		0x30
#define REG_DONE		0x34
#define  DONE_VALID		BIT(31)
#define  DONE_ERRORS		GENMASK(11, 8)
#define  DONE_COOKIE		GENMASK(7, 0)
#define REG_DONE_FRAME		0x38
#define REG_POP			0x3c
#define REG_FRAMES		0x40
#define REG_DROPPED		0x44
#define REG_GAIN_R		0x4c
#define REG_GAIN_B		0x54
#define REG_MATRIX(i)		(0x58 + 4 * (i))
#define REG_METER(i)		(0x80 + 4 * (i))
#define REG_SENSOR_STREAM	0x104
#define REG_SENSOR_EXPOSURE	0x108
#define REG_SENSOR_GAIN		0x10c
#define REG_SENSOR_RATE		0x110
#define REG_SENSOR_SIZE		0x114

#define FL_ALIGN		128	/* bytes: every address and line length */
#define FL_SLOTS		8	/* the chip holds at most five buffers at once */
#define FL_WATCH_FRAMES		4	/* this many frame times without a picture is suspicious */

#define CID_MATRIX		(V4L2_CID_USER_BASE | 0x1001)
#define CID_METER		(V4L2_CID_USER_BASE | 0x1002)

struct fl_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct fl_camera {
	struct device *dev;
	void __iomem *regs;
	struct v4l2_device v4l2;
	struct video_device video;
	struct vb2_queue queue;
	struct v4l2_ctrl_handler controls;
	struct v4l2_ctrl *pattern;
	struct dentry *debugfs;
	struct delayed_work watchdog;
	int irq;

	struct mutex lock;		/* one ioctl at a time */
	struct v4l2_pix_format format;
	u32 rate;			/* frames per second */

	spinlock_t hw;			/* everything below, and the chip's two queues */
	struct list_head waiting;	/* from user space, not yet given to the chip */
	struct fl_buffer *slot[FL_SLOTS];	/* what the chip has, by cookie */
	bool streaming;
	u64 start_ns;			/* when the picture in progress began */
	u32 finished, watched;
	u32 interrupts, rescued, broken, stuck;
};

static u32 fl_read(struct fl_camera *cam, u32 reg)
{
	return readl(cam->regs + reg);
}

static void fl_write(struct fl_camera *cam, u32 reg, u32 value)
{
	writel(value, cam->regs + reg);
}

/* ---- Buffers and the chip */

static void fl_refill(struct fl_camera *cam)
{
	u32 room = FIELD_GET(STATUS_ROOM, fl_read(cam, REG_STATUS));
	unsigned int cookie;

	lockdep_assert_held(&cam->hw);
	for (cookie = 0; cookie < FL_SLOTS && room; cookie++) {
		struct fl_buffer *buf;
		dma_addr_t y, c;

		if (cam->slot[cookie])
			continue;
		buf = list_first_entry_or_null(&cam->waiting, struct fl_buffer, list);
		if (!buf)
			return;
		list_del(&buf->list);
		cam->slot[cookie] = buf;
		y = vb2_dma_contig_plane_dma_addr(&buf->vb.vb2_buf, 0);
		c = y + cam->format.bytesperline * cam->format.height;
		fl_write(cam, REG_Y_LO, lower_32_bits(y));
		fl_write(cam, REG_Y_HI, upper_32_bits(y));
		fl_write(cam, REG_C_LO, lower_32_bits(c));
		fl_write(cam, REG_C_HI, upper_32_bits(c));
		fl_write(cam, REG_PUSH, cookie);
		room--;
	}
}

/* Returns how many pictures were collected. */
static unsigned int fl_collect(struct fl_camera *cam)
{
	unsigned int count = 0;
	u32 done;

	lockdep_assert_held(&cam->hw);
	while ((done = fl_read(cam, REG_DONE)) & DONE_VALID) {
		u32 cookie = FIELD_GET(DONE_COOKIE, done), errors = FIELD_GET(DONE_ERRORS, done);
		u32 frame = fl_read(cam, REG_DONE_FRAME);
		struct fl_buffer *buf;

		fl_write(cam, REG_POP, 1);
		count++;
		if (cookie >= FL_SLOTS || !cam->slot[cookie]) {
			dev_err_ratelimited(cam->dev, "the chip returned a buffer it was never given: %u\n", cookie);
			continue;
		}
		buf = cam->slot[cookie];
		cam->slot[cookie] = NULL;
		buf->vb.sequence = frame;
		buf->vb.field = V4L2_FIELD_NONE;
		buf->vb.vb2_buf.timestamp = cam->start_ns;
		if (errors)
			cam->broken++;
		vb2_buffer_done(&buf->vb.vb2_buf, errors ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
	}
	cam->finished += count;
	return count;
}

static irqreturn_t fl_interrupt(int irq, void *data)
{
	struct fl_camera *cam = data;
	u32 status = fl_read(cam, REG_IRQ_STATUS);

	if (!status)
		return IRQ_NONE;
	/* Clear first. A picture that finishes from here on must raise a new interrupt. */
	fl_write(cam, REG_IRQ_STATUS, status);

	guard(spinlock)(&cam->hw);
	cam->interrupts++;
	if (!cam->streaming)
		return IRQ_HANDLED;
	/* Collect before noting the new start: anything finished belongs to the picture before. */
	fl_collect(cam);
	if (status & IRQ_START) {
		const struct v4l2_event event = {
			.type = V4L2_EVENT_FRAME_SYNC,
			.u.frame_sync.frame_sequence = fl_read(cam, REG_FRAMES) - 1,
		};

		cam->start_ns = ktime_get_ns();
		v4l2_event_queue(&cam->video, &event);
	}
	fl_refill(cam);
	return IRQ_HANDLED;
}

static unsigned long fl_watch_time(struct fl_camera *cam)
{
	return msecs_to_jiffies(1000 * FL_WATCH_FRAMES / cam->rate) + 1;
}

static void fl_watchdog(struct work_struct *work)
{
	struct fl_camera *cam = container_of(to_delayed_work(work), struct fl_camera, watchdog);

	guard(spinlock_irqsave)(&cam->hw);
	if (!cam->streaming)
		return;
	if (cam->finished == cam->watched) {
		if (fl_collect(cam)) {
			cam->rescued++;
			cam->start_ns = ktime_get_ns();
			fl_refill(cam);
		} else {
			/* No light, or memory is stuck. The chip recovers by itself, so say it once and keep watching. */
			if (!cam->stuck++)
				dev_warn(cam->dev, "no pictures: %s\n", fl_read(cam, REG_STATUS) & STATUS_BUSY ?
					 "memory does not answer" : "the sensor is silent");
		}
	} else {
		cam->stuck = 0;
	}
	cam->watched = cam->finished;
	schedule_delayed_work(&cam->watchdog, fl_watch_time(cam));
}

static void fl_chip_start(struct fl_camera *cam)
{
	/* A restart empties both queues and the counters, and keeps the settings. */
	fl_write(cam, REG_CTRL, CTRL_RESTART);
	fl_write(cam, REG_SIZE, cam->format.height << 16 | cam->format.width);
	fl_write(cam, REG_STRIDE, cam->format.bytesperline);
	fl_write(cam, REG_SENSOR_RATE, cam->rate);
	scoped_guard(spinlock_irqsave, &cam->hw) {
		cam->streaming = true;
		cam->start_ns = ktime_get_ns();
		cam->watched = cam->finished;
		cam->stuck = 0;
		fl_refill(cam);
	}
	fl_write(cam, REG_IRQ_ENABLE, IRQ_DONE | IRQ_START | IRQ_DROPPED);
	fl_write(cam, REG_CTRL, CTRL_ENABLE | (cam->pattern->cur.val ? CTRL_PATTERN : 0));
	fl_write(cam, REG_SENSOR_STREAM, 1);
	schedule_delayed_work(&cam->watchdog, fl_watch_time(cam));
}

/* Afterwards the chip will not touch memory, and every buffer is on the waiting list. */
static void fl_chip_stop(struct fl_camera *cam)
{
	unsigned int i;
	u32 status;

	fl_write(cam, REG_CTRL, 0);
	fl_write(cam, REG_IRQ_ENABLE, 0);
	if (readl_poll_timeout(cam->regs + REG_STATUS, status, !(status & STATUS_BUSY), 500, 1000000)) {
		dev_err(cam->dev, "a write to memory never finished, restarting the chip\n");
		fl_write(cam, REG_CTRL, CTRL_RESTART);
	}
	fl_write(cam, REG_SENSOR_STREAM, 0);
	scoped_guard(spinlock_irqsave, &cam->hw)
		cam->streaming = false;
	synchronize_irq(cam->irq);
	cancel_delayed_work_sync(&cam->watchdog);

	guard(spinlock_irqsave)(&cam->hw);
	for (i = FL_SLOTS; i-- > 0;) {
		if (cam->slot[i])
			list_add(&cam->slot[i]->list, &cam->waiting);
		cam->slot[i] = NULL;
	}
}

static void fl_return_all(struct fl_camera *cam, enum vb2_buffer_state state)
{
	struct fl_buffer *buf, *next;

	guard(spinlock_irqsave)(&cam->hw);
	list_for_each_entry_safe(buf, next, &cam->waiting, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int fl_queue_setup(struct vb2_queue *q, unsigned int *count, unsigned int *planes,
			  unsigned int sizes[], struct device *devs[])
{
	struct fl_camera *cam = vb2_get_drv_priv(q);

	if (*planes)
		return sizes[0] < cam->format.sizeimage ? -EINVAL : 0;
	*planes = 1;
	sizes[0] = cam->format.sizeimage;
	return 0;
}

static int fl_buf_prepare(struct vb2_buffer *vb)
{
	struct fl_camera *cam = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < cam->format.sizeimage)
		return -EINVAL;
	/* Memory from another device can start anywhere. The chip cannot write anywhere. */
	if (!IS_ALIGNED(vb2_dma_contig_plane_dma_addr(vb, 0), FL_ALIGN))
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, cam->format.sizeimage);
	return 0;
}

static void fl_buf_queue(struct vb2_buffer *vb)
{
	struct fl_camera *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct fl_buffer *buf = container_of(to_vb2_v4l2_buffer(vb), struct fl_buffer, vb);

	guard(spinlock_irqsave)(&cam->hw);
	list_add_tail(&buf->list, &cam->waiting);
	if (cam->streaming)
		fl_refill(cam);
}

static int fl_start_streaming(struct vb2_queue *q, unsigned int count)
{
	fl_chip_start(vb2_get_drv_priv(q));
	return 0;
}

static void fl_stop_streaming(struct vb2_queue *q)
{
	struct fl_camera *cam = vb2_get_drv_priv(q);

	fl_chip_stop(cam);
	fl_return_all(cam, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops fl_queue_ops = {
	.queue_setup = fl_queue_setup,
	.buf_prepare = fl_buf_prepare,
	.buf_queue = fl_buf_queue,
	.start_streaming = fl_start_streaming,
	.stop_streaming = fl_stop_streaming,
};

/* ---- Controls */

static int fl_set_control(struct v4l2_ctrl *ctrl)
{
	struct fl_camera *cam = container_of(ctrl->handler, struct fl_camera, controls);
	unsigned int i;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		fl_write(cam, REG_SENSOR_EXPOSURE, ctrl->val);
		return 0;
	case V4L2_CID_ANALOGUE_GAIN:
		fl_write(cam, REG_SENSOR_GAIN, ctrl->val);
		return 0;
	case V4L2_CID_RED_BALANCE:
		fl_write(cam, REG_GAIN_R, ctrl->val);
		return 0;
	case V4L2_CID_BLUE_BALANCE:
		fl_write(cam, REG_GAIN_B, ctrl->val);
		return 0;
	case V4L2_CID_TEST_PATTERN: {
		u32 now = fl_read(cam, REG_CTRL) & ~CTRL_PATTERN;

		fl_write(cam, REG_CTRL, now | (ctrl->val ? CTRL_PATTERN : 0));
		return 0;
	}
	case CID_MATRIX:
		for (i = 0; i < 9; i++)
			fl_write(cam, REG_MATRIX(i), ctrl->p_new.p_s32[i] & 0xfff);
		return 0;
	}
	return -EINVAL;
}

static int fl_get_control(struct v4l2_ctrl *ctrl)
{
	struct fl_camera *cam = container_of(ctrl->handler, struct fl_camera, controls);
	unsigned int i;

	for (i = 0; i < 4; i++)
		ctrl->p_new.p_u32[i] = fl_read(cam, REG_METER(i));
	return 0;
}

static const struct v4l2_ctrl_ops fl_control_ops = {
	.s_ctrl = fl_set_control,
	.g_volatile_ctrl = fl_get_control,
};

static const char * const fl_patterns[] = { "Disabled", "Colour Bars" };

static const struct v4l2_ctrl_config fl_matrix = {
	.ops = &fl_control_ops,
	.id = CID_MATRIX,
	.name = "Colour Matrix",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = -2048,
	.max = 2047,
	.step = 1,
	.dims = { 9 },
};

/* Red, green and blue light in the last picture, and how many pixels were too bright to measure. */
static const struct v4l2_ctrl_config fl_meter = {
	.ops = &fl_control_ops,
	.id = CID_METER,
	.name = "Light Meter",
	.type = V4L2_CTRL_TYPE_U32,
	.max = U32_MAX,
	.step = 1,
	.dims = { 4 },
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
};

/* What this sensor needs to show a grey wall as grey in daylight, and to separate its overlapping colour filters. */
static const s32 fl_daylight[9] = { 342, -85, -1, -63, 376, -57, 7, -127, 376 };

static int fl_add_controls(struct fl_camera *cam)
{
	struct v4l2_ctrl_handler *h = &cam->controls;
	struct v4l2_ctrl *matrix;

	v4l2_ctrl_handler_init(h, 8);
	v4l2_ctrl_new_std(h, &fl_control_ops, V4L2_CID_EXPOSURE, 20, 200000, 1, 10000);
	v4l2_ctrl_new_std(h, &fl_control_ops, V4L2_CID_ANALOGUE_GAIN, 256, 4096, 1, 256);
	v4l2_ctrl_new_std(h, &fl_control_ops, V4L2_CID_RED_BALANCE, 0, 4095, 1, 416);
	v4l2_ctrl_new_std(h, &fl_control_ops, V4L2_CID_BLUE_BALANCE, 0, 4095, 1, 416);
	cam->pattern = v4l2_ctrl_new_std_menu_items(h, &fl_control_ops, V4L2_CID_TEST_PATTERN,
						    ARRAY_SIZE(fl_patterns) - 1, 0, 0, fl_patterns);
	matrix = v4l2_ctrl_new_custom(h, &fl_matrix, NULL);
	v4l2_ctrl_new_custom(h, &fl_meter, NULL);
	if (h->error)
		return h->error;
	memcpy(matrix->p_new.p_s32, fl_daylight, sizeof(fl_daylight));
	memcpy(matrix->p_cur.p_s32, fl_daylight, sizeof(fl_daylight));
	cam->v4l2.ctrl_handler = h;
	return v4l2_ctrl_handler_setup(h);
}

/* ---- What programs can ask */

static int fl_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "firstlight", sizeof(cap->driver));
	strscpy(cap->card, "First Light camera", sizeof(cap->card));
	return 0;
}

static int fl_enum_format(struct file *file, void *fh, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_NV12;
	return 0;
}

/* One format and one size, so asking for another gets this one, as V4L2 wants. */
static int fl_format(struct file *file, void *fh, struct v4l2_format *f)
{
	struct fl_camera *cam = video_drvdata(file);

	f->fmt.pix = cam->format;
	return 0;
}

static int fl_set_format(struct file *file, void *fh, struct v4l2_format *f)
{
	struct fl_camera *cam = video_drvdata(file);

	if (vb2_is_busy(&cam->queue))
		return -EBUSY;
	return fl_format(file, fh, f);
}

static int fl_enum_sizes(struct file *file, void *fh, struct v4l2_frmsizeenum *f)
{
	struct fl_camera *cam = video_drvdata(file);

	if (f->index || f->pixel_format != V4L2_PIX_FMT_NV12)
		return -EINVAL;
	f->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	f->discrete.width = cam->format.width;
	f->discrete.height = cam->format.height;
	return 0;
}

static const u32 fl_rates[] = { 5, 10, 15, 20, 24, 25, 30, 60 };

static int fl_enum_rates(struct file *file, void *fh, struct v4l2_frmivalenum *f)
{
	struct fl_camera *cam = video_drvdata(file);

	if (f->index >= ARRAY_SIZE(fl_rates) || f->pixel_format != V4L2_PIX_FMT_NV12 ||
	    f->width != cam->format.width || f->height != cam->format.height)
		return -EINVAL;
	f->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	f->discrete.numerator = 1;
	f->discrete.denominator = fl_rates[f->index];
	return 0;
}

static int fl_get_rate(struct file *file, void *fh, struct v4l2_streamparm *p)
{
	struct fl_camera *cam = video_drvdata(file);

	if (p->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	p->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	p->parm.capture.timeperframe.numerator = 1;
	p->parm.capture.timeperframe.denominator = cam->rate;
	p->parm.capture.readbuffers = 4;
	return 0;
}

static int fl_set_rate(struct file *file, void *fh, struct v4l2_streamparm *p)
{
	struct fl_camera *cam = video_drvdata(file);
	struct v4l2_fract *t = &p->parm.capture.timeperframe;
	u32 want, best = 30, i;

	if (p->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	if (vb2_is_streaming(&cam->queue))
		return -EBUSY;
	if (t->numerator && t->denominator) {
		want = t->denominator / t->numerator;
		best = fl_rates[0];
		for (i = 0; i < ARRAY_SIZE(fl_rates); i++)
			if (abs_diff(fl_rates[i], want) < abs_diff(best, want))
				best = fl_rates[i];
	}
	cam->rate = best;
	return fl_get_rate(file, fh, p);
}

static int fl_enum_input(struct file *file, void *fh, struct v4l2_input *i)
{
	if (i->index)
		return -EINVAL;
	i->type = V4L2_INPUT_TYPE_CAMERA;
	strscpy(i->name, "Sensor", sizeof(i->name));
	return 0;
}

static int fl_get_input(struct file *file, void *fh, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int fl_set_input(struct file *file, void *fh, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int fl_subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_FRAME_SYNC)
		return v4l2_event_subscribe(fh, sub, 4, NULL);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops fl_ioctls = {
	.vidioc_querycap = fl_querycap,
	.vidioc_enum_fmt_vid_cap = fl_enum_format,
	.vidioc_g_fmt_vid_cap = fl_format,
	.vidioc_try_fmt_vid_cap = fl_format,
	.vidioc_s_fmt_vid_cap = fl_set_format,
	.vidioc_enum_framesizes = fl_enum_sizes,
	.vidioc_enum_frameintervals = fl_enum_rates,
	.vidioc_g_parm = fl_get_rate,
	.vidioc_s_parm = fl_set_rate,
	.vidioc_enum_input = fl_enum_input,
	.vidioc_g_input = fl_get_input,
	.vidioc_s_input = fl_set_input,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_log_status = v4l2_ctrl_log_status,
	.vidioc_subscribe_event = fl_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations fl_file_ops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* ---- Coming and going */

static int fl_stats_show(struct seq_file *out, void *unused)
{
	struct fl_camera *cam = out->private;

	guard(spinlock_irqsave)(&cam->hw);
	seq_printf(out, "interrupts %u\nfinished %u\nrescued %u\nbroken %u\ndropped %u\n",
		   cam->interrupts, cam->finished, cam->rescued, cam->broken, fl_read(cam, REG_DROPPED));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(fl_stats);

/* The last program has closed the camera. It may have been unplugged long ago. */
static void fl_release(struct v4l2_device *v4l2)
{
	struct fl_camera *cam = container_of(v4l2, struct fl_camera, v4l2);

	v4l2_ctrl_handler_free(&cam->controls);
	v4l2_device_unregister(&cam->v4l2);
	mutex_destroy(&cam->lock);
	kfree(cam);
}

static int fl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fl_camera *cam;
	void __iomem *regs;
	int irq, ret;
	u32 size;

	regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(regs))
		return PTR_ERR(regs);
	if (readl(regs + REG_ID) != FL_ID)
		return dev_err_probe(dev, -ENODEV, "this is not a First Light chip\n");
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return dev_err_probe(dev, ret, "no usable DMA\n");

	/* Not devm: a program may keep the camera open after the device is gone. fl_release() frees it. */
	cam = kzalloc(sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;
	cam->dev = dev;
	cam->regs = regs;
	cam->irq = irq;
	cam->rate = 30;
	mutex_init(&cam->lock);
	spin_lock_init(&cam->hw);
	INIT_LIST_HEAD(&cam->waiting);
	INIT_DELAYED_WORK(&cam->watchdog, fl_watchdog);

	size = fl_read(cam, REG_SENSOR_SIZE);
	cam->format.width = size & 0xffff;
	cam->format.height = size >> 16;
	cam->format.pixelformat = V4L2_PIX_FMT_NV12;
	cam->format.field = V4L2_FIELD_NONE;
	cam->format.bytesperline = ALIGN(cam->format.width, FL_ALIGN);
	cam->format.sizeimage = cam->format.bytesperline * cam->format.height * 3 / 2;
	cam->format.colorspace = V4L2_COLORSPACE_SRGB;
	cam->format.ycbcr_enc = V4L2_YCBCR_ENC_601;
	cam->format.quantization = V4L2_QUANTIZATION_LIM_RANGE;
	cam->format.xfer_func = V4L2_XFER_FUNC_SRGB;

	fl_write(cam, REG_CTRL, CTRL_RESTART);
	cam->v4l2.release = fl_release;
	ret = v4l2_device_register(dev, &cam->v4l2);
	if (ret) {
		kfree(cam);
		return ret;
	}
	ret = fl_add_controls(cam);
	if (ret)
		goto put;

	cam->queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	cam->queue.io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	cam->queue.dev = dev;
	cam->queue.drv_priv = cam;
	cam->queue.buf_struct_size = sizeof(struct fl_buffer);
	cam->queue.ops = &fl_queue_ops;
	cam->queue.mem_ops = &vb2_dma_contig_memops;
	cam->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_SOE;
	cam->queue.min_queued_buffers = 2;
	cam->queue.lock = &cam->lock;
	ret = vb2_queue_init(&cam->queue);
	if (ret)
		goto put;

	ret = devm_request_irq(dev, irq, fl_interrupt, 0, dev_name(dev), cam);
	if (ret)
		goto put;

	strscpy(cam->video.name, "firstlight", sizeof(cam->video.name));
	cam->video.v4l2_dev = &cam->v4l2;
	cam->video.fops = &fl_file_ops;
	cam->video.ioctl_ops = &fl_ioctls;
	cam->video.queue = &cam->queue;
	cam->video.lock = &cam->lock;
	cam->video.release = video_device_release_empty;
	cam->video.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	video_set_drvdata(&cam->video, cam);
	platform_set_drvdata(pdev, cam);
	ret = video_register_device(&cam->video, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto free_irq;

	cam->debugfs = debugfs_create_dir("firstlight", NULL);
	debugfs_create_file("stats", 0444, cam->debugfs, cam, &fl_stats_fops);
	dev_info(dev, "%ux%u, %s\n", cam->format.width, cam->format.height, video_device_node_name(&cam->video));
	return 0;

free_irq:
	devm_free_irq(dev, irq, cam);
put:
	v4l2_device_put(&cam->v4l2);
	return ret;
}

static void fl_remove(struct platform_device *pdev)
{
	struct fl_camera *cam = platform_get_drvdata(pdev);

	debugfs_remove_recursive(cam->debugfs);
	/* Stops the chip and wakes everyone who waits for a picture. From here, every call gets ENODEV. */
	vb2_video_unregister_device(&cam->video);
	fl_write(cam, REG_IRQ_ENABLE, 0);
	devm_free_irq(&pdev->dev, cam->irq, cam);
	v4l2_device_disconnect(&cam->v4l2);
	v4l2_device_put(&cam->v4l2);
}

static int fl_suspend(struct device *dev)
{
	struct fl_camera *cam = dev_get_drvdata(dev);

	if (vb2_is_streaming(&cam->queue))
		fl_chip_stop(cam);
	return 0;
}

static int fl_resume(struct device *dev)
{
	struct fl_camera *cam = dev_get_drvdata(dev);
	int ret = v4l2_ctrl_handler_setup(&cam->controls);	/* the chip may have lost its settings */

	if (!ret && vb2_is_streaming(&cam->queue))
		fl_chip_start(cam);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(fl_pm, fl_suspend, fl_resume);

static const struct of_device_id fl_match[] = {
	{ .compatible = "firstlight,camera" },
	{ }
};
MODULE_DEVICE_TABLE(of, fl_match);

static struct platform_driver fl_driver = {
	.probe = fl_probe,
	.remove = fl_remove,
	.driver = {
		.name = "firstlight",
		.of_match_table = fl_match,
		.pm = pm_sleep_ptr(&fl_pm),
	},
};
module_platform_driver(fl_driver);

MODULE_DESCRIPTION("First Light camera capture");
MODULE_LICENSE("GPL");
