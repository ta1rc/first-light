// Turns pixels into the NV12 memory layout: a full-size plane of brightness, then a half-size plane of colour pairs.
// Colour is the average of four pixels, so one line of half-finished sums is remembered.
module pack #(
    parameter MAX_WIDTH = 1280
) (
    input  wire         clk, rst,
    input  wire         in_valid,
    input  wire [11:0]  in_x, in_y,
    input  wire [7:0]   luma, cb, cr,
    output reg          y_valid, c_valid,
    output reg  [127:0] y_word, c_word
);
    localparam AW = $clog2(MAX_WIDTH / 2);
    reg  [17:0] sums [0:MAX_WIDTH/2-1];  // from the even line above
    reg  [17:0] above;
    reg  [7:0]  cb0, cr0;
    wire [8:0]  cb2 = {1'b0, cb0} + {1'b0, cb}, cr2 = {1'b0, cr0} + {1'b0, cr};
    wire [AW-1:0] slot = in_x[AW:1];
    wire [9:0]  cb4 = {1'b0, above[17:9]} + {1'b0, cb2} + 10'd2, cr4 = {1'b0, above[8:0]} + {1'b0, cr2} + 10'd2;

    always @(posedge clk) begin
        y_valid <= 0;
        c_valid <= 0;
        if (in_valid) begin
            above <= sums[slot];  // read while the left pixel of the pair passes, used on the right one
            y_word[{in_x[3:0], 3'd0} +: 8] <= luma;
            y_valid <= in_x[3:0] == 4'd15 && !rst;
            if (!in_x[0]) begin cb0 <= cb; cr0 <= cr; end
            else if (!in_y[0]) sums[slot] <= {cb2, cr2};
            else begin
                c_word[{in_x[3:1], 4'd0} +: 16] <= {cr4[9:2], cb4[9:2]};
                c_valid <= in_x[3:0] == 4'd15 && !rst;
            end
        end
    end
    wire unused = &{1'b0, in_x[11:AW+1], in_y[11:1], cb4[1:0], cr4[1:0]};
endmodule
