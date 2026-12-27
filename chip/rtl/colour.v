// From raw sensor values to a colour picture: black level, white balance, demosaic, colour matrix, gamma, YCbCr.
// One pixel per clock, always. Nothing here can stall, because a sensor cannot be asked to wait.
module colour #(
    parameter MAX_WIDTH = 1280
) (
    input  wire        clk,
    input  wire        rst,       // also between frames: forget everything
    input  wire [11:0] width, height,
    input  wire [9:0]  black,
    input  wire [11:0] gain_r, gain_g, gain_b,  // 256 = 1.0
    input  wire [35:0] row_r, row_g, row_b,     // colour matrix: three signed 12-bit numbers each, 256 = 1.0
    input  wire        linear,                  // skip gamma
    input  wire        in_valid,
    input  wire [9:0]  in,                      // RGGB
    output reg         out_valid,
    output reg  [11:0] out_x, out_y,
    output reg  [7:0]  out_luma, out_cb, out_cr
);
    // Scan position. Every line has one extra step and every frame one extra line: the last pixels need a neighbour that
    // does not exist, and it takes a step to notice.
    reg  [11:0] sx, sy;
    wire        extra = sx == width || (sy == height && height != 0);
    wire        step  = in_valid || (extra && !done);
    reg         done;
    always @(posedge clk)
        if (rst) begin sx <= 0; sy <= 0; done <= 0; end
        else if (step) begin
            if (sx == width) begin
                sx <= 0;
                sy <= sy + 12'd1;
                if (sy == height) done <= 1;
            end else sx <= sx + 12'd1;
        end

    // Black level and white balance.
    reg  [11:0] gain;
    always @(*) case ({sy[0], sx[0]})
        2'b00: gain = gain_r;
        2'b11: gain = gain_b;
        default: gain = gain_g;
    endcase
    wire [9:0]  above = in > black ? in - black : 10'd0;
    reg         a_step;
    reg  [11:0] a_x, a_y;
    reg  [21:0] a_scaled;
    always @(posedge clk) begin
        a_step   <= step && !rst;
        a_x      <= sx;
        a_y      <= sy;
        a_scaled <= above * gain;
    end
    wire [9:0] a_pix = a_scaled[21:18] != 0 ? 10'd1023 : a_scaled[17:8];

    // The two lines above, in block RAM. Read on this clock, written back one step later.
    localparam AW = $clog2(MAX_WIDTH);
    reg [19:0] lines [0:MAX_WIDTH-1];
    reg [19:0] b_above;
    reg        b_step;
    reg [11:0] b_x, b_y;
    reg [9:0]  b_pix;
    always @(posedge clk) begin
        b_above <= lines[a_x[AW-1:0]];
        b_step  <= a_step && !rst;
        b_x <= a_x; b_y <= a_y; b_pix <= a_pix;
        if (b_step && b_x != width) lines[b_x[AW-1:0]] <= {b_above[9:0], b_pix};
    end

    // A 3x3 window. At the edges the missing neighbour is the one from the opposite side, which has the same colour.
    wire [9:0] n2 = b_pix, n1 = b_above[9:0], n0 = b_above[19:10];
    wire [9:0] top = b_y == 12'd1 ? n2 : n0, bottom = b_y == height ? n0 : n2;
    reg  [29:0] left, mid;                   // columns b_x-2 and b_x-1, each {top, middle, bottom}
    wire [29:0] fresh = {top, n1, bottom};
    wire [29:0] l = b_x == 12'd1 ? fresh : left, r = b_x == width ? left : fresh;
    always @(posedge clk) if (b_step) begin left <= mid; mid <= fresh; end

    reg         c_valid;
    reg  [11:0] c_x, c_y;
    reg  [9:0]  c_mid, c_row, c_col, c_cross, c_diag;
    wire [10:0] row_sum = l[19:10] + r[19:10] + 11'd1, col_sum = mid[29:20] + mid[9:0] + 11'd1;
    wire [11:0] cross_sum = 12'(l[19:10]) + 12'(r[19:10]) + 12'(mid[29:20]) + 12'(mid[9:0]) + 12'd2;
    wire [11:0] diag_sum = 12'(l[29:20]) + 12'(l[9:0]) + 12'(r[29:20]) + 12'(r[9:0]) + 12'd2;
    always @(posedge clk) begin
        c_valid <= b_step && !rst && b_x != 0 && b_y != 0;
        c_x <= b_x - 12'd1; c_y <= b_y - 12'd1;
        c_mid <= mid[19:10]; c_row <= row_sum[10:1]; c_col <= col_sum[10:1]; c_cross <= cross_sum[11:2]; c_diag <= diag_sum[11:2];
    end
    reg         d_valid;
    reg  [11:0] d_x, d_y;
    reg  [9:0]  d_r, d_g, d_b;
    always @(posedge clk) begin
        d_valid <= c_valid && !rst; d_x <= c_x; d_y <= c_y;
        case ({c_y[0], c_x[0]})
            2'b00: begin d_r <= c_mid;  d_g <= c_cross; d_b <= c_diag; end
            2'b01: begin d_r <= c_row;  d_g <= c_mid;   d_b <= c_col;  end
            2'b10: begin d_r <= c_col;  d_g <= c_mid;   d_b <= c_row;  end
            2'b11: begin d_r <= c_diag; d_g <= c_cross; d_b <= c_mid;  end
        endcase
    end

    // Colour matrix: the sensor's red is not the screen's red.
    wire [29:0] e_rgb;
    genvar i;
    generate for (i = 0; i < 3; i = i + 1) begin : row
        wire [35:0] m = i == 0 ? row_r : i == 1 ? row_g : row_b;
        wire signed [11:0] m0 = m[35:24], m1 = m[23:12], m2 = m[11:0];
        reg  signed [22:0] p0, p1, p2;
        reg  signed [24:0] sum;
        always @(posedge clk) begin
            p0 <= m0 * $signed({1'b0, d_r});
            p1 <= m1 * $signed({1'b0, d_g});
            p2 <= m2 * $signed({1'b0, d_b});
            sum <= 25'(p0) + 25'(p1) + 25'(p2) + 25'sd128;
        end
        wire signed [16:0] whole = sum[24:8];
        assign e_rgb[29 - 10*i -: 10] = whole < 0 ? 10'd0 : whole > 17'sd1023 ? 10'd1023 : whole[9:0];
        wire unused = &{1'b0, sum[7:0]};
    end endgenerate

    // Gamma: spends the 8 bits where the eye can tell shades apart.
    wire [23:0] f_curve;
    reg  [23:0] f_plain;
    generate for (i = 0; i < 3; i = i + 1) begin : curve
        gamma gamma_i (.clk(clk), .in(e_rgb[29 - 10*i -: 10]), .out(f_curve[23 - 8*i -: 8]));
        always @(posedge clk) f_plain[23 - 8*i -: 8] <= e_rgb[29 - 10*i -: 8];
    end endgenerate
    reg  [23:0] f;  // on its own clock: block RAM answers late, and the multipliers after it need all their time
    always @(posedge clk) f <= linear ? f_plain : f_curve;
    wire [15:0] fr = {8'd0, f[23:16]}, fg = {8'd0, f[15:8]}, fb = {8'd0, f[7:0]};

    // BT.601, limited range. The offsets are added before the shift, so nothing is ever negative.
    reg [15:0] y1, y2, u1, u2, v1, v2;
    wire [15:0] y_sum = y1 + y2, u_sum = u1 - u2, v_sum = v1 - v2;
    always @(posedge clk) begin
        y1 <= 16'd66 * fr + 16'd129 * fg;       y2 <= 16'd25 * fb + 16'd4224;
        u1 <= 16'd112 * fb + 16'd32896;         u2 <= 16'd38 * fr + 16'd74 * fg;
        v1 <= 16'd112 * fr + 16'd32896;         v2 <= 16'd94 * fg + 16'd18 * fb;
    end

    // The position travels beside the pixel: products, sums, gamma, its register, YCbCr products, then the output register.
    reg [24:0] along [0:4];
    integer k;
    always @(posedge clk) begin
        along[0] <= {d_valid && !rst, d_x, d_y};
        for (k = 1; k < 5; k = k + 1) along[k] <= rst ? 25'd0 : along[k-1];
        out_valid <= along[4][24] && !rst;
        out_x <= along[4][23:12];
        out_y <= along[4][11:0];
        out_luma <= y_sum[15:8]; out_cb <= u_sum[15:8]; out_cr <= v_sum[15:8];
    end
    wire unused = &{1'b0, a_scaled[7:0], row_sum[0], col_sum[0], cross_sum[1:0], diag_sum[1:0], y_sum[7:0], u_sum[7:0], v_sum[7:0]};
endmodule
