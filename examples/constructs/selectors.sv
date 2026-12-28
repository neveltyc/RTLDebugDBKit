// check-rtl: expect-fail icarus -- static locals in automatic functions
module selector_pin(input logic d);
endmodule

module selector_source(input logic [3:0] data);
    typedef struct packed { logic [3:0] field; logic [1:0] pad; } item_t;
    item_t [1:0] items;
endmodule

module selectors(input logic clk, a, idx, input logic [3:0] v,
                 input logic [1:0][3:0] bank, output logic [3:0] y4);
    function automatic int flip();
        static bit h;
        h = !h;
        return int'(!h);
    endfunction
    function automatic int wrap();
        return flip();
    endfunction
    function automatic int pick(input int n);
        return n + 1;
    endfunction
    function automatic logic pass(input logic bit_in);
        return bit_in;
    endfunction
    localparam int IDX = pick(1);
    typedef struct packed { logic [3:0] field; logic [1:0] pad; } record_t;
    record_t rec;
    logic [3:0] mem [0:1];
    logic rd, upper, nonstatic, nested, variable_idx, field_bit, from_mem;
    logic [1:0] part, down;
    logic [3:0] written;
    always @(posedge clk) begin
        y4[flip()] <= a;
        rd <= v[flip()];
        upper <= bank[1][flip()];
        nonstatic <= bank[flip()][idx];
        nested <= bank[flip()][wrap()];
        variable_idx <= bank[1][idx];
        field_bit <= rec.field[wrap()];
        from_mem <= mem[0][flip()];
        part <= v[flip() +: 2];
        down <= v[flip()+2 -: 2];
        written[flip() +: 2] <= v[3:2];
    end
    wire safe_fn = v[pick(1)];
    wire type_query = v[$bits(flip())-31];
    wire skipped = v[1 ? 2 : flip()];
    wire predicate = v[flip() != 0 ? 1 : 2];
    wire skipped_or = v[1 || flip()];
    wire skipped_and = v[0 && flip()];
    wire active_and = v[1 && flip()];
    wire [1:0] fixed_range = v[pick(1):pick(0)];
    wire [1:0] fixed_width = v[1 +: pick(1)];
    wire oob = bank[1][4-flip()];
    wire safe_param = v[IDX];
    wire mixed = v[3] ^ v[flip()];
    wire via_call = pass(v[flip()]);
    selector_pin sink(.d(v[flip()]));
    selector_source source(.data(v));
    wire xmr = source.data[flip()];
    wire [3:0] member = source.items[flip()].field;
    for (genvar g = 0; g < 2; g++) begin : lanes
        wire selected = v[g];
    end
endmodule
