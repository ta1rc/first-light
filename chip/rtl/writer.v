// Writes the two planes to memory over AXI4, in bursts of up to eight 16-byte beats.
//
// One rule matters more than speed: `busy` stays high until memory has answered for every byte that was sent. Software
// frees or reuses a buffer when the chip says it is done, so a write still on its way would land in someone else's memory.
module writer (
    input  wire         clk, rst,
    input  wire         start,           // take the addresses and begin a frame
    input  wire         abort,           // begin no more bursts
    input  wire [63:0]  y_base, c_base,  // on 128-byte boundaries, so no burst crosses a 4 KB page
    input  wire [15:0]  stride,
    input  wire [11:0]  width, height,
    input  wire         y_push, c_push,
    input  wire [127:0] y_word, c_word,
    output wire         busy,
    output reg          finished,        // the whole frame is in memory
    output reg          overflow,        // memory was too slow and pixels were lost
    output reg          refused,         // memory answered with an error
    // AXI4 write channels
    output reg          awvalid,
    input  wire         awready,
    output reg  [63:0]  awaddr,
    output reg  [7:0]   awlen,
    output reg          wvalid,
    input  wire         wready,
    output wire [127:0] wdata,
    output wire         wlast,
    input  wire         bvalid,
    output wire         bready,
    input  wire [1:0]   bresp
);
    wire [127:0] y_head, c_head;
    wire [7:0]   y_used;
    wire [6:0]   c_used;
    wire         y_full, c_full;
    reg          plane;  // 0 brightness, 1 colour
    wire         beat = wvalid && wready;
    fifo #(.BITS(7)) y_fifo (.clk(clk), .rst(rst || start), .push(y_push), .pop(beat && !plane), .in(y_word), .head(y_head), .used(y_used), .full(y_full));
    fifo #(.BITS(6)) c_fifo (.clk(clk), .rst(rst || start), .push(c_push), .pop(beat && plane), .in(c_word), .head(c_head), .used(c_used), .full(c_full));
    assign wdata = plane ? c_head : y_head;

    // For each plane: where its current line starts, how many beats of it are written, how many lines are left.
    reg  [63:0] y_line, c_line;
    reg  [7:0]  y_beat, c_beat;
    reg  [11:0] y_left, c_left;
    wire [7:0]  beats = width[11:4];
    wire [7:0]  y_rest = beats - y_beat, c_rest = beats - c_beat;
    wire [3:0]  y_burst = y_rest > 8'd8 ? 4'd8 : y_rest[3:0], c_burst = c_rest > 8'd8 ? 4'd8 : c_rest[3:0];
    wire        y_ready = y_left != 0 && y_used >= {4'd0, y_burst}, c_ready = c_left != 0 && c_used >= {3'd0, c_burst};

    localparam IDLE = 2'd0, SEND = 2'd1, ANSWER = 2'd2;
    reg  [1:0] state;
    reg  [3:0] count;    // beats still to send
    reg  [3:0] length;
    reg        running;
    assign busy   = running || state != IDLE;
    assign wlast  = count == 4'd1;
    assign bready = state == ANSWER;
    wire       take_c = c_ready;  // colour first: its waiting line is shorter

    always @(posedge clk) begin
        finished <= 0;
        if (rst) begin
            state <= IDLE; awvalid <= 0; wvalid <= 0; running <= 0; overflow <= 0; refused <= 0; count <= 0; plane <= 0; length <= 0;
            y_left <= 0; c_left <= 0; y_beat <= 0; c_beat <= 0; y_line <= 0; c_line <= 0; awaddr <= 0; awlen <= 0;
        end else begin
            if (running && ((y_push && y_full) || (c_push && c_full))) overflow <= 1;
            case (state)
                IDLE: if (running) begin
                    if (abort || overflow || refused) running <= 0;
                    else if (y_left == 0 && c_left == 0) begin running <= 0; finished <= 1; end
                    else if (y_ready || c_ready) begin
                        plane   <= take_c;
                        awaddr  <= take_c ? c_line + {52'd0, c_beat, 4'd0} : y_line + {52'd0, y_beat, 4'd0};
                        awlen   <= {4'd0, (take_c ? c_burst : y_burst) - 4'd1};
                        length  <= take_c ? c_burst : y_burst;
                        count   <= take_c ? c_burst : y_burst;
                        awvalid <= 1;
                        state   <= SEND;
                    end
                end
                SEND: begin  // address first, then data: slower than sending both, and simpler to get right
                    if (awvalid && awready) begin awvalid <= 0; wvalid <= 1; end
                    if (beat) begin
                        count <= count - 4'd1;
                        if (wlast) begin wvalid <= 0; state <= ANSWER; end
                    end
                end
                ANSWER: if (bvalid) begin
                    state <= IDLE;
                    if (bresp != 0) refused <= 1;
                    if (!plane) begin
                        if (y_beat + {4'd0, length} == beats) begin y_beat <= 0; y_line <= y_line + {48'd0, stride}; y_left <= y_left - 12'd1; end
                        else y_beat <= y_beat + {4'd0, length};
                    end else begin
                        if (c_beat + {4'd0, length} == beats) begin c_beat <= 0; c_line <= c_line + {48'd0, stride}; c_left <= c_left - 12'd1; end
                        else c_beat <= c_beat + {4'd0, length};
                    end
                end
                default: state <= IDLE;
            endcase
            if (start) begin
                running <= 1; overflow <= 0; refused <= 0;
                y_line <= y_base; c_line <= c_base; y_beat <= 0; c_beat <= 0;
                y_left <= height; c_left <= {1'b0, height[11:1]};
            end
        end
    end
    wire unused = &{1'b0, width[3:0], height[0]};
endmodule
