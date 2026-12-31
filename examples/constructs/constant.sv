// check-rtl: expect-fail icarus -- unpacked structures and assignment patterns
module constant_pin #(parameter int W = 8)(input logic [W-1:0] d);
endmodule
module constant_real(input real d);
endmodule
module constant_array(input logic [7:0] d [0:3]);
endmodule

module constant_top(input logic clk, input logic [3:0] a, output logic [7:0] y);
    constant_pin #(16) extend(.d({4'h1,4'h2}));
    constant_pin truncate(.d({8'h11,4'h1,4'h2}));
    constant_pin #(16) repeat_value(.d({2{4'h3}}));
    constant_pin #(16) mixed(.d({a,4'h2}));
    constant_pin cut(.d({a,8'h12}));
    constant_pin #(257) ones(.d('1));
    constant_pin #(65536) same_fill(.d('1));
    constant_pin #(65536) x_fill(.d('x));
    constant_pin #(65536) z_fill(.d('z));
    constant_pin #(65536) zero_fill(.d('0));
    constant_pin #(65536) pattern(.d({8192{8'b10xz01zx}}));
    constant_pin #(65536) fill(.d({65536{1'b1}}));
    constant_real real_pin(.d(1.5));
    constant_array array_pin(.d('{default:'0}));

    logic [7:0] mem [0:3];
    typedef struct {logic v; logic [3:0] d;} state_t;
    state_t state;
    real r;
    string s;
    always_ff @(posedge clk) begin
        mem <= '{default:'0};
        state <= '{default:'0};
    end
    initial begin
        r = 1.5;
        s = "abc";
    end
    wire [65535:0] wide = '1;
    wire [7:0] x;
    wire [3:0] z;
    assign {x,z} = {4'h1,4'h2,a};
    wire [5:0] middle;
    wire [2:0] top;
    wire [6:0] bottom;
    assign {top,middle,bottom} = {4'hf,4'b0xz1,4'hc,a};
    function automatic logic [3:0] source();
        return a;
    endfunction
    function automatic logic [3:0] bridge();
        return source();
    endfunction
    wire [3:0] bridged = bridge();
    function logic toggle();
        static bit held;
        held = !held;
        return held;
    endfunction
    wire toggled = !toggle();
    function automatic logic [3:0] pass(input logic [3:0] v);
        return v;
    endfunction
    always_comb begin
        y = {pass(source()), pass({a,4'hc})};
        if (pass(4'h1)) y = 0;
        if (pass(bridge())) y = a;
    end
    wire [3:0] low = {a,4'hf};
    wire [3:0] low_rep = {2{a,4'hf}};
    wire [7:0] packed_low = {4'hc,4'({source(),4'hb})};
    constant_pin #(16) sign_pad(.d(signed'({4'hf,a})));
    constant_pin partial(.d({a[3:1],6'h30}));
    logic choice;
    always @(posedge clk) begin
        case (toggle())
            1'b1: choice <= 1;
            default: choice <= 0;
        endcase
    end
    wire [7:0] first, second;
    constant_table u_first(a[1:0], first), u_second(a[3:2], second);
endmodule

module constant_table(input logic [1:0] sel, output logic [7:0] result);
    localparam logic [7:0] TBL [4] = '{0,1,2,3};
    always_comb result = TBL[sel];
endmodule
