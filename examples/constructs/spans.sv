// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// check-rtl: expect-fail verilator -- SV-2009 pattern matching not implemented
// check-rtl: expect-fail icarus -- SV-2009 pattern matching not implemented

`define SPAN_PAIR(a, b) {a, b}
`define SPAN_WRITE(dst, val) dst <= val

module span_sink(input logic [1:0] d, input logic en, input logic spare = 1'b0,
                 output wire unused);
    assign unused = en && d[0];
endmodule

module span_bit(input logic bit_in);
endmodule

module span_pair(input logic [1:0] d);
endmodule

module spans(input logic clk, x, y, output logic [1:0] q);
    wire equal = ((x == y)), other = (x != y);
    wire [1:0] pair;
    assign pair = `SPAN_PAIR(x, y);
    wire cross_file;
    assign cross_file =
`include "spans_cond.svh"
    ;
    span_sink u(.d({x,
                    y}), .en(x && (y)), .unused());
    span_bit bits[1:0](.bit_in({x, y}));
    span_pair pairs[1:0](.d({{x,y,clk},equal}));

    function automatic logic both(input logic a, b);
        return (a && b);
    endfunction

    always @(posedge (clk && x)) begin
        /* 字节 */	if ((x && y) &&& (x || y))
            q <= {y,
                  x};
        else
            `SPAN_WRITE(q, `SPAN_PAIR(x, y));
        if (
`include "spans_cond.svh"
        ) q <= {cross_file, x};
        case ((pair))
            (2'b10), (2'b01): q <= pair;
            default: q <= {both(x, y), equal};
        endcase
        case (q) matches
            2'b00 &&& (x && other): q <= pair;
            2'b11: q <= 0;
            default: q <= 1;
        endcase
    end

    initial begin
        for (int i = 0; i < 2; i++) $display(i);
        repeat ((2)) $display(x);
        while (x) @(posedge clk);
        do @(posedge clk); while (!y);
        foreach (pair[j]) $display(j);
        forever @(posedge clk);
    end

`line 900 "examples/constructs/spans.sv" 0
    wire mapped = x;
    initial if (mapped) $display(y);
endmodule

`undef SPAN_WRITE
`undef SPAN_PAIR
