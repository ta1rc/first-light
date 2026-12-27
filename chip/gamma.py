"""Writes rtl/gamma.v, the sRGB curve as a table: 10 bits of light in, 8 bits of screen value out."""

from pathlib import Path


def srgb(light: float) -> float:
    return 12.92 * light if light <= 0.0031308 else 1.055 * light ** (1 / 2.4) - 0.055


TABLE = [round(255 * srgb(i / 1023)) for i in range(1024)]

if __name__ == "__main__":
    rows = "".join(f"            10'd{i}: out <= 8'd{v};\n" for i, v in enumerate(TABLE))
    text = f"""// Written by chip/gamma.py. Do not edit.
module gamma (
    input  wire       clk,
    input  wire [9:0] in,
    output reg  [7:0] out
);
    always @(posedge clk)
        case (in)
{rows}        endcase
endmodule
"""
    (Path(__file__).parent / "rtl" / "gamma.v").write_text(text)
