// First Light camera chip. Register map and programming rules: docs/CHIP.md.
//
//   sensor -> colour -> pack -> writer -> memory
//                 a queue of empty buffers in, a queue of finished ones out
module camera (
    input  wire         clk, rst,
    // sensor: frame valid, line valid, 10-bit RGGB
    input  wire         fv, lv,
    input  wire [9:0]   pixel,
    // registers
    input  wire         reg_write,
    input  wire [7:0]   reg_addr,
    input  wire [31:0]  reg_wdata,
    output reg  [31:0]  reg_rdata,
    output wire         irq,
    // memory
    output wire         awvalid,
    input  wire         awready,
    output wire [63:0]  awaddr,
    output wire [7:0]   awlen,
    output wire         wvalid,
    input  wire         wready,
    output wire [127:0] wdata,
    output wire         wlast,
    input  wire         bvalid,
    output wire         bready,
    input  wire [1:0]   bresp
);
    localparam ID = 32'h464C434D;  // "FLCM"
    localparam A_ID = 8'h00, A_VERSION = 8'h04, A_CTRL = 8'h08, A_STATUS = 8'h0C, A_IRQ_STATUS = 8'h10, A_IRQ_ENABLE = 8'h14,
               A_SIZE = 8'h18, A_STRIDE = 8'h1C, A_Y_LO = 8'h20, A_Y_HI = 8'h24, A_C_LO = 8'h28, A_C_HI = 8'h2C, A_PUSH = 8'h30,
               A_DONE = 8'h34, A_DONE_FRAME = 8'h38, A_POP = 8'h3C, A_FRAMES = 8'h40, A_DROPPED = 8'h44, A_BLACK = 8'h48,
               A_GAIN_R = 8'h4C, A_GAIN_G = 8'h50, A_GAIN_B = 8'h54, A_SUM_R = 8'h80, A_SUM_G = 8'h84,
               A_SUM_B = 8'h88, A_CLIPPED = 8'h8C;
    localparam I_DONE = 0, I_START = 1, I_DROPPED = 2;

    wire write_ctrl = reg_write && reg_addr == A_CTRL;
    reg  restart;                       // lasts one clock: like rst, but the settings stay
    wire clear = rst || restart;

    // ---- Settings
    reg         enable, pattern, linear;
    reg  [2:0]  irq_status, irq_enable;
    reg  [11:0] width, height;
    reg  [15:0] stride;
    reg  [63:0] y_next, c_next;
    reg  [9:0]  black;
    reg  [11:0] gain_r, gain_g, gain_b;
    reg  [35:0] row_r, row_g, row_b;  // colour matrix
    // What the frame in progress uses. Copied when it starts, so a change never tears a picture.
    reg  [9:0]  f_black;
    reg  [35:0] f_gain;
    reg  [35:0] f_row_r, f_row_g, f_row_b;
    reg         f_linear, f_pattern;

    // ---- Empty buffers waiting to be filled
    reg  [135:0] queue [0:3];
    reg  [2:0]   q_in, q_out;
    wire [2:0]   q_used = q_in - q_out;
    wire [135:0] q_head = queue[q_out[1:0]];
    wire         push = reg_write && reg_addr == A_PUSH && !q_used[2];

    // ---- Finished buffers waiting to be collected: at most the four queued and the one in progress
    reg  [43:0]  done [0:7];         // errors, cookie, frame number
    reg  [3:0]   d_in, d_out;
    wire         d_any = d_in != d_out;
    wire [43:0]  d_head = done[d_out[2:0]];

    // ---- One frame
    reg          fv1, lv1;
    reg  [9:0]   px1;
    reg  [31:0]  frames, dropped, frame;
    reg  [7:0]   cookie;
    reg          active, short, stopping;
    reg  [11:0]  x, y;
    wire         frame_begins = fv && !fv1, frame_ends = !fv && fv1;
    wire         writer_busy, finished, overflow, refused;
    wire         start = frame_begins && enable && q_used != 0 && !active && !writer_busy && !clear;
    // The sensor's frame is over, or there is no point in going on, and memory has answered for everything.
    wire         give_up = short || stopping || overflow || refused;
    wire         closed = active && !start && (finished || (give_up && !writer_busy));
    wire [3:0]   errors = {stopping, short, refused, overflow};

    // Colour bars, made of raw values so that they test the colour path too.
    wire [2:0]   bar = 3'd7 - x[8:6];
    wire         bar_on = y[0] ? (x[0] ? bar[0] : bar[2]) : (x[0] ? bar[2] : bar[1]);
    wire [9:0]   bars = bar_on ? 10'd800 : 10'd64;

    wire         take = active && lv1 && fv1 && x < width && y < height;
    reg          t_valid;
    reg  [9:0]   t_pix;
    always @(posedge clk) begin
        t_valid <= take && !clear && !start;
        t_pix   <= f_pattern ? bars : px1;
    end

    wire        c_valid;
    wire [11:0] c_x, c_y;
    wire [7:0]  luma, cb, cr;
    colour colour_i (.clk(clk), .rst(clear || start || !active), .width(width), .height(height), .black(f_black), .gain_r(f_gain[35:24]),
        .gain_g(f_gain[23:12]), .gain_b(f_gain[11:0]), .row_r(f_row_r), .row_g(f_row_g), .row_b(f_row_b), .linear(f_linear), .in_valid(t_valid), .in(t_pix),
        .out_valid(c_valid), .out_x(c_x), .out_y(c_y), .out_luma(luma), .out_cb(cb), .out_cr(cr));
    wire         y_push, c_push;
    wire [127:0] y_word, c_word;
    pack pack_i (.clk(clk), .rst(clear || start || !active), .in_valid(c_valid), .in_x(c_x), .in_y(c_y), .luma(luma), .cb(cb), .cr(cr),
        .y_valid(y_push), .c_valid(c_push), .y_word(y_word), .c_word(c_word));
    writer writer_i (.clk(clk), .rst(clear), .start(start), .abort(short || stopping), .y_base(q_head[135:72]), .c_base(q_head[71:8]),
        .stride(stride), .width(width), .height(height), .y_push(y_push), .c_push(c_push), .y_word(y_word), .c_word(c_word),
        .busy(writer_busy), .finished(finished), .overflow(overflow), .refused(refused), .awvalid(awvalid), .awready(awready),
        .awaddr(awaddr), .awlen(awlen), .wvalid(wvalid), .wready(wready), .wdata(wdata), .wlast(wlast), .bvalid(bvalid),
        .bready(bready), .bresp(bresp));

    // ---- What auto exposure and auto white balance need: how much of each colour, and how many pixels were too bright
    reg  [31:0] sum_r, sum_g, sum_b, clipped, last_r, last_g, last_b, last_clipped;
    wire [31:0] light = {22'd0, px1 > f_black ? px1 - f_black : 10'd0};

    assign irq = |(irq_status & irq_enable);

    always @(posedge clk) begin
        restart <= write_ctrl && reg_wdata[31];
        if (rst) begin
            enable <= 0; pattern <= 0; linear <= 0; irq_enable <= 0;
            width <= 12'd640; height <= 12'd480; stride <= 16'd640; y_next <= 0; c_next <= 0;
            black <= 10'd64; gain_r <= 12'd256; gain_g <= 12'd256; gain_b <= 12'd256;
            row_r <= {12'd256, 12'd0, 12'd0}; row_g <= {12'd0, 12'd256, 12'd0}; row_b <= {12'd0, 12'd0, 12'd256};
        end else if (reg_write) begin
            case (reg_addr)
                A_CTRL: begin
                    enable  <= reg_wdata[0] && !reg_wdata[31] && width != 0 && height != 0;
                    pattern <= reg_wdata[1];
                    linear  <= reg_wdata[2];
                end
                A_IRQ_ENABLE: irq_enable <= reg_wdata[2:0];
                // The shape may only change while the chip is off.
                A_SIZE:   if (!enable && !active && reg_wdata[11:0] <= 12'd1280) begin width <= {reg_wdata[11:4], 4'd0}; height <= {reg_wdata[27:17], 1'b0}; end
                A_STRIDE: if (!enable && !active) stride <= {reg_wdata[15:7], 7'd0};
                A_Y_LO:   y_next[31:0]  <= {reg_wdata[31:7], 7'd0};
                A_Y_HI:   y_next[63:32] <= reg_wdata;
                A_C_LO:   c_next[31:0]  <= {reg_wdata[31:7], 7'd0};
                A_C_HI:   c_next[63:32] <= reg_wdata;
                A_BLACK:  black  <= reg_wdata[9:0];
                A_GAIN_R: gain_r <= reg_wdata[11:0];
                A_GAIN_G: gain_g <= reg_wdata[11:0];
                A_GAIN_B: gain_b <= reg_wdata[11:0];
                8'h58: row_r[35:24] <= reg_wdata[11:0];
                8'h5C: row_r[23:12] <= reg_wdata[11:0];
                8'h60: row_r[11:0] <= reg_wdata[11:0];
                8'h64: row_g[35:24] <= reg_wdata[11:0];
                8'h68: row_g[23:12] <= reg_wdata[11:0];
                8'h6C: row_g[11:0] <= reg_wdata[11:0];
                8'h70: row_b[35:24] <= reg_wdata[11:0];
                8'h74: row_b[23:12] <= reg_wdata[11:0];
                8'h78: row_b[11:0] <= reg_wdata[11:0];
                default: ;
            endcase
        end

        fv1 <= fv; lv1 <= lv; px1 <= pixel;
        if (clear) begin
            irq_status <= 0; q_in <= 0; q_out <= 0; d_in <= 0; d_out <= 0; active <= 0; short <= 0; stopping <= 0;
            frames <= 0; dropped <= 0; frame <= 0; cookie <= 0; x <= 0; y <= 0;
            sum_r <= 0; sum_g <= 0; sum_b <= 0; clipped <= 0; last_r <= 0; last_g <= 0; last_b <= 0; last_clipped <= 0;
            f_black <= 0; f_gain <= 0; f_row_r <= 0; f_row_g <= 0; f_row_b <= 0; f_linear <= 0; f_pattern <= 0;
        end else begin
            // Write 1 to clear. Events are recorded further down, so one that happens on this same clock is not lost.
            if (reg_write && reg_addr == A_IRQ_STATUS) irq_status <= irq_status & ~reg_wdata[2:0];

            if (push) begin queue[q_in[1:0]] <= {y_next, c_next, reg_wdata[7:0]}; q_in <= q_in + 3'd1; end
            if (reg_write && reg_addr == A_POP && d_any) d_out <= d_out + 4'd1;

            if (frame_begins && enable) begin
                frames <= frames + 32'd1;
                if (!start) begin dropped <= dropped + 32'd1; irq_status[I_DROPPED] <= 1; end
            end
            if (start) begin
                q_out <= q_out + 3'd1;
                cookie <= q_head[7:0];
                frame <= frames;
                active <= 1; short <= 0; stopping <= 0; x <= 0; y <= 0;
                sum_r <= 0; sum_g <= 0; sum_b <= 0; clipped <= 0;
                f_black <= black; f_gain <= {gain_r, gain_g, gain_b}; f_row_r <= row_r; f_row_g <= row_g; f_row_b <= row_b; f_linear <= linear; f_pattern <= pattern;
                irq_status[I_START] <= 1;
            end else if (active) begin
                if (lv1) x <= x + 12'd1;
                if (lv1 && !lv) begin x <= 0; y <= y + 12'd1; end
                if (take) begin
                    case ({y[0], x[0]})
                        2'b00: sum_r <= sum_r + light;
                        2'b11: sum_b <= sum_b + light;
                        default: sum_g <= sum_g + light;
                    endcase
                    if (px1 >= 10'd1020) clipped <= clipped + 32'd1;
                end
                if (frame_ends && y + (lv1 ? 12'd1 : 12'd0) < height) short <= 1;
                if (frame_begins && !closed) short <= 1;  // the previous picture never got finished
                if (!enable) stopping <= 1;
                if (closed) begin
                    active <= 0;
                    last_r <= sum_r; last_g <= sum_g; last_b <= sum_b; last_clipped <= clipped;
                    done[d_in[2:0]] <= {errors, cookie, frame};
                    d_in <= d_in + 4'd1;
                    irq_status[I_DONE] <= 1;
                end
            end
        end
    end

    always @(*) begin
        case (reg_addr)
            A_ID:         reg_rdata = ID;
            A_VERSION:    reg_rdata = 32'h0001_0000;
            A_CTRL:       reg_rdata = {29'd0, linear, pattern, enable};
            A_STATUS:     reg_rdata = {25'd0, 3'd4 - q_used, 3'd0, active || writer_busy};
            A_IRQ_STATUS: reg_rdata = {29'd0, irq_status};
            A_IRQ_ENABLE: reg_rdata = {29'd0, irq_enable};
            A_SIZE:       reg_rdata = {4'd0, height, 4'd0, width};
            A_STRIDE:     reg_rdata = {16'd0, stride};
            A_DONE:       reg_rdata = {d_any, 19'd0, d_any ? d_head[43:32] : 12'd0};
            A_DONE_FRAME: reg_rdata = d_any ? d_head[31:0] : 32'd0;
            A_FRAMES:     reg_rdata = frames;
            A_DROPPED:    reg_rdata = dropped;
            A_BLACK:      reg_rdata = {22'd0, black};
            A_GAIN_R:     reg_rdata = {20'd0, gain_r};
            A_GAIN_G:     reg_rdata = {20'd0, gain_g};
            A_GAIN_B:     reg_rdata = {20'd0, gain_b};
            A_SUM_R:      reg_rdata = last_r;
            A_SUM_G:      reg_rdata = last_g;
            A_SUM_B:      reg_rdata = last_b;
            A_CLIPPED:    reg_rdata = last_clipped;
            default:      reg_rdata = 32'd0;
        endcase
    end
endmodule
