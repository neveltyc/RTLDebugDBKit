package index_pkg;
    function int fidx(input int r, c);
        return r * 4 + c;
    endfunction
endpackage

module index_pin(input wire d, input wire [15:0] m);
endmodule

module indexfn(input wire [15:0] in, output wire [15:0] out);
    function integer idx;
        input integer r, c;
        idx = r * 4 + c;
    endfunction
    function integer offset(input integer c);
        begin
            offset = idx(1, c);
        end
    endfunction
    genvar i, j;
    generate
        for (i=0; i<4; i=i+1) begin : rows
            for (j=0; j<4; j=j+1) begin : cols
                assign out[idx(i,j)] = in[idx(j,i)];
            end
        end
    endgenerate
    index_pin u(.d(in[index_pkg::fidx(1,2)]), .m(in));
    wire crossed = u.m[offset(1)];

    function bit previous(input bit v);
        previous = previous ^ v;
    endfunction
    function bit indirect(input bit v);
        return previous(v);
    endfunction
    function bit partial(input bit v);
        if (v) partial = 1;
    endfunction
    function bit local_state(input bit v);
        bit held;
        local_state = held ^ v;
    endfunction
    function bit old_return(input bit v);
        return old_return ^ v;
    endfunction
    function bit [1:0] incomplete(input bit v);
        incomplete[0] = v;
    endfunction
    function bit compound(input bit v);
        compound ^= v;
    endfunction
    wire old_read = in[old_return(1)];
    wire slice_only = in[incomplete(1)];
    wire update = in[compound(1)];
    wire feedback = in[previous(1)];
    wire chained = in[indirect(1)];
    wire conditional = in[partial(0)];
    wire retained = in[local_state(1)];
endmodule
