// A waiting line in block RAM. `head` is the oldest word; it is right once the word has been inside for two clocks.
module fifo #(
    parameter BITS = 7, WIDTH = 128
) (
    input  wire             clk, rst,
    input  wire             push, pop,
    input  wire [WIDTH-1:0] in,
    output reg  [WIDTH-1:0] head,
    output wire [BITS:0]    used,
    output wire             full
);
    reg [WIDTH-1:0] mem [0:(1<<BITS)-1];
    reg [BITS:0]    wr, rd;
    reg             pushed;
    wire [BITS:0]   next = rd + {{BITS{1'b0}}, pop};
    assign used = wr - rd;
    assign full = used[BITS];
    always @(posedge clk) begin
        pushed <= push;
        if (pop || pushed) head <= mem[next[BITS-1:0]];  // reading only when needed saves power
        if (push && !full) mem[wr[BITS-1:0]] <= in;
        if (rst) begin wr <= 0; rd <= 0; end
        else begin
            if (push && !full) wr <= wr + 1'b1;
            rd <= next;
        end
    end
endmodule
