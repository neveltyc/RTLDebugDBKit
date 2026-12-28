// check-rtl: expect-fail icarus -- static locals in automatic functions
package fold_cfg;
    function automatic bit has(input int p);
        return p > 2;
    endfunction
endpackage

module fold_pin(input logic [7:0] d);
endmodule

module folding #(parameter int P = 5)(input logic clk, a, output logic y);
    function automatic int lg(input int p);
        return $clog2(p) - 1;
    endfunction
    function automatic int inc(input int v);
        inc = v + 1;
    endfunction
    function automatic bit enabled(input int p);
        bit result = fold_cfg::has(p);
        return result;
    endfunction
    function automatic int flip();
        static bit held;
        held = !held;
        return int'(!held);
    endfunction
    function automatic int wrapped();
        int v = flip();
        return v;
    endfunction
    function bit legacy(input bit set);
        if (set) legacy = 1;
    endfunction
    function automatic int recursive(input int n);
        if (n == 0) return 1;
        return recursive(n-1);
    endfunction

    function automatic int reset_index(ref int index);
        index = 0;
        return 1;
    endfunction
    int idx, other;
    function automatic int reset_global();
        idx = 0;
        return 1;
    endfunction
    function automatic int reset_pair();
        {idx, other} = 64'd0;
        return 1;
    endfunction
    function automatic bit sample();
        return a;
    endfunction
    function automatic bit from_init();
        bit v = sample();
        return v;
    endfunction
    wire from_variable = from_init();
    wire [7:0] folded = inc(3);
    wire [7:0] assigned;
    assign assigned = inc(3);
    fold_pin u(.d(inc(3)));
    wire guarded = wrapped();
    wire dynamic_value = enabled(int'(a));
    wire cycle = recursive(1);
    localparam bit ON = fold_cfg::has(P);
    always_comb begin
        y = 0;
        if (fold_cfg::has(P)) y = a;
        if (lg(P) > 7) y = a;
        if (enabled(P) && enabled(P)) y = a;
        if (ON) y = a;
        if (legacy(0)) y = a;
        if (wrapped() != 0) y = a;
        case (lg(P))
            2: y = a;
            default: y = 0;
        endcase
        case (2)
            lg(P): y = a;
            default: y = 0;
        endcase
        case (2)
            wrapped(): y = a;
            default: y = 0;
        endcase
    end
    logic r;
    always @(posedge clk) begin
        for (int i=0; i<flip(); i++) r <= a;
        for (int j=flip(); j<1; j++) r <= a;
        for (int k=0; k<2; k=k+1+wrapped()) r <= a;
        repeat (wrapped()) r <= a;
        for (int l=0; l<lg(P); l=inc(l)) r <= a;
        repeat (lg(P)) r <= a;
        repeat (0) r <= a;
        repeat (lg(2)) r <= a;
        repeat (a) r <= a;
        for (idx=2, idx=flip(); idx<1; idx++) r <= a;
        for (idx=2, other=reset_index(idx); idx<1; idx++) r <= a;
        for (idx=0, other=3; idx<2; idx++) r <= a;
        for (idx=2, other=reset_global(); idx<1; idx++) r <= a;
        for (idx=2, other=reset_pair(); idx<1; idx++) r <= a;
        for (int u=2, v=reset_index(u); u<1; u++) r <= a;
        for (int w=2, x=w--; w<2; w++) r <= a;
        for (int k2=0; k2<2; k2=inc(k2)) begin
            automatic int x = k2++;
            r <= a;
        end
    end
endmodule
