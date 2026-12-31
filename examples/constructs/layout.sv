// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// check-rtl: expect-fail icarus -- no support for unpacked structs
// check-rtl: expect-fail verilator -- no support for void in tagged unions

package layout_pkg;
    typedef struct packed { logic valid; } flag_t;
    typedef struct packed { logic valid; } other_flag_t;
    flag_t saved;
endpackage

class layout_class #(int N);
    typedef struct packed { logic valid; } flag_t;
endclass

module dimension_probe #(parameter type T);
    T value;
    if ($dimensions(value) == 2) begin : dimension
        logic marker;
    end
endmodule

module layout_probe #(parameter type T);
    if (type(T) == type(layout_pkg::flag_t)) begin : matched
        logic marker;
    end
    if ($typename(T) == "reg") begin : spelling
        logic marker;
    end
    if ($typename(T) == "realtime") begin : real_spelling
        logic marker;
    end
    if (type(T) == type(layout_class#(0)::flag_t)) begin : class_match
        logic marker;
    end
endmodule

// Both specializations pass "layout_source.word_t" as T. The same member
// select must land on different bits even though both words are eight bits.
module layout_sink #(parameter type T = logic) (input T p, output logic y);
    assign y = p.a[0];
endmodule

module layout_source #(parameter int W = 3) (input logic [7:0] x, output logic y);
    typedef struct packed { logic [W-1:0] a; logic [7-W:0] b; } word_t;
    word_t word;
    assign word = x;
    layout_sink #(.T(word_t)) sink(word, y);
endmodule

interface layout_bus #(parameter type T);
    typedef T word_t;
endinterface

interface layout_link(layout_bus src);
    typedef src.word_t word_t;
    word_t payload;
endinterface

module layout_reader(layout_link bus);
    typedef bus.word_t local_t;
    local_t sample;
    assign sample = bus.payload;
    wire y = sample.data;
endmodule

module layout_value #(parameter P);
    var type(P) arr;
    assign arr = P;
    wire y = arr[0][0];
endmodule

module layout_bit #(parameter type T)(input T p);
    if ($dimensions(p.data) == 1) begin : vec
        wire bit_zero = p.data[0];
    end
    always_comb begin
        automatic logic flag;
        flag = p.data;
    end
endmodule

module layout_names;
    struct packed { logic \cpu3 ; logic \always ; logic \a.b ; logic \d[0] ; } s;
    struct packed { logic cpu3; logic \always ; logic \a.b ; logic \d[0] ; } plain;
    logic \cpu4 ;
endmodule

module layout(input logic [7:0] x, input logic [7:7] singleton,
              output logic y3, y5, selected);
    layout_source #(.W(3)) s3(x, y3);
    layout_source #(.W(5)) s5(x, y5);
    typedef struct packed { logic data; } scalar_t;
    typedef struct packed { logic [0:0] data; } vector_t;
    scalar_t scalar;
    vector_t vector;
    layout_bit #(scalar_t) bs(scalar);
    layout_bit #(vector_t) bv(vector);
    layout_bus #(scalar_t) b0();
    layout_bus #(vector_t) b1();
    layout_link l0(b0), l1(b1);
    layout_reader r0(l0), r1(l1);

    typedef logic [3:0] ascending_t [0:1];
    typedef logic [3:0] descending_t [1:0];
    localparam ascending_t A = '{1,2};
    localparam descending_t B = '{1,2};
    layout_value #(A) va();
    layout_value #(B) vb();
    layout_probe #(layout_pkg::flag_t) flag_a();
    layout_probe #(layout_pkg::other_flag_t) flag_b();
    layout_probe #(logic) plain();
    layout_probe #(reg) register_type();
    layout_probe #(real) plain_real();
    layout_probe #(realtime) real_time();
    layout_probe #(layout_class#(0)::flag_t) class_a();
    layout_probe #(layout_class#(1)::flag_t) class_b();
    typedef logic bit_list_t[];
    typedef logic [0:0] vector_list_t[];
    dimension_probe #(bit_list_t) bit_list();
    dimension_probe #(vector_list_t) vector_list();

    logic one [-4:-4];
    logic [-1:2][3:0] mem [-2:1];
    int count;
    enum logic [7:6] {Idle, Busy} state;
    typedef struct packed { logic [3:0] hi, lo; } pair_t;
    union packed { logic [7:0] raw; pair_t pair; } packet;
    struct { logic [1:0] tag; pair_t pair; } record;
    union { logic [7:0] wide; logic [3:0] narrow; } overlay;

    typedef logic [3:0] first_t;
    typedef logic [3:0] second_t;
    struct packed { first_t data; } first;
    struct packed { second_t data; } second;
    layout_names names();
    wire [4:0] escaped = {names.s.\cpu3 , names.s.\always , names.s.\a.b ,
                          names.s.\d[0] , names.\cpu4 };

    logic dynamic_array[];
    struct { string text; } string_only;
    struct { logic fixed_bit; string text; } dynamic_record;
    union tagged packed { void Empty; logic [3:0] Data; } tagged_value;

    assign selected = singleton[7] ^ one[-4] ^ mem[0][0][1] ^
                      packet.pair.hi[1] ^ record.pair.lo[1] ^
                      overlay.narrow[2] ^ layout_pkg::saved.valid;
endmodule
