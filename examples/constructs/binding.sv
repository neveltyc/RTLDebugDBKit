module binding_pin(input logic [7:0] d);
endmodule

module binary_pin(input bit [7:0] d);
endmodule

module binding_top(input logic a, input logic [3:0] data, output logic q);
    logic r;
    function automatic logic inner(input logic v);
        logic tmp;
        tmp = v;
        return tmp;
    endfunction
    function automatic logic outer(input logic u);
        outer = inner(u);
    endfunction
    always_comb begin
        q = 0;
        if (1'b0) begin
            logic r;
            r = a;
            if (outer(r)) q = a;
        end
        if (outer(1'b1)) q = a;
        if (inner($time)) q = a;
    end

    if (1) begin : gen
        wire local_wire = inner(a);
    end
    initial $display("%b %b", inner(1'b0), inner($time));
    wire [3:0] hi, lo, k, j;
    assign {hi, lo} = 8'ha5;
    assign {k, j} = {data, 4'hc};
    wire [7:0] init_bits = 8'b0xz1_0000;
    wire [7:0] random_bits;
    assign random_bits = $urandom();
    wire [63:0] now_bits = $time;
    logic [3:0] indexed_bits;
    always_comb for (int n = 0; n < 4; n++)
        indexed_bits[n] = n[0];

    binding_pin sign_ext(.d(4'shf));
    binding_pin truncation(.d(16'h1c2d));
    binding_pin four_state(.d(8'bx01z_10zz));
    binding_pin mixed(.d({data,4'hc}));
    binding_pin runtime_value(.d($urandom()));
    binary_pin two_mixed(.d({data,4'hz}));
    binary_pin two_repeat(.d({2{4'hx}}));
    binary_pin two_concat(.d({4'hx,4'hz}));
    bit [3:0] two;
    logic [3:0] four;
    always_comb {two, four} = {4'hx, 4'hz};
endmodule
