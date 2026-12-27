// The chip has far more pins than an FPGA, because inside a real system most of them lead to other logic. This wrapper
// puts a register on every pin and feeds them all through a few real ones, so that the tools measure the chip itself.
module fpga_wrapper (input wire clk, rst, in, output reg out);
    localparam IN = 1 + 1 + 10 + 1 + 8 + 32 + 1 + 1 + 1 + 2, OUT = 32 + 1 + 1 + 64 + 8 + 1 + 128 + 1 + 1;
    reg  [IN-1:0]  shift_in, pins_in;
    wire [OUT-1:0] pins_out;
    reg  [OUT-1:0] held, shift_out;
    reg  [7:0]     count;
    camera camera_i (.clk(clk), .rst(rst), .fv(pins_in[0]), .lv(pins_in[1]), .pixel(pins_in[11:2]), .reg_write(pins_in[12]), .reg_addr(pins_in[20:13]),
        .reg_wdata(pins_in[52:21]), .awready(pins_in[53]), .wready(pins_in[54]), .bvalid(pins_in[55]), .bresp(pins_in[57:56]),
        .reg_rdata(pins_out[31:0]), .irq(pins_out[32]), .awvalid(pins_out[33]), .awaddr(pins_out[97:34]), .awlen(pins_out[105:98]),
        .wvalid(pins_out[106]), .wdata(pins_out[234:107]), .wlast(pins_out[235]), .bready(pins_out[236]));
    always @(posedge clk) begin
        count <= rst ? 8'd0 : count + 8'd1;
        shift_in <= {shift_in[IN-2:0], in};
        if (count[5:0] == 0) pins_in <= shift_in;
        held <= pins_out;
        shift_out <= count == 0 ? held : {1'b0, shift_out[OUT-1:1]};
        out <= shift_out[0];
    end
endmodule
