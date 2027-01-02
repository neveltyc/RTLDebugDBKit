// check-rtl: expect-fail icarus -- functions with output arguments

logic unit_source;

package proc_pkg;
    function automatic logic put(output logic out_arg);
        out_arg = 1'b1;
        return 1'b0;
    endfunction
endpackage

module proc_child;
    logic [3:0] q;
    logic bound, pkg_bound;
endmodule

module proc_writes(input logic clk, rst_n, en, d);
    proc_child u();
    logic q, mixed_q, event_q, waited, implicit_q, delayed, held;
    logic [1:0] level_q;
    always_ff @(posedge clk or negedge rst_n)
        if (!rst_n) q <= 0;
        else q <= d;
    always @(posedge clk or en) mixed_q <= d;
    always @(posedge (clk & en)) event_q <= d;
    always @(en or d) level_q[en] = d;
    always @* implicit_q = d;
    logic empty_q;
    always @* empty_q = 1'b0;
    always #5 delayed = d;
    always begin
        @(posedge clk);
        $display(d);
    end
    always begin
        $display(d);
        @(posedge clk);
    end

    // The two additional waits must not change the header's classification.
    always @(posedge clk) begin
        @(negedge en);
        @(d);
        waited <= unit_source;
        u.q[2:1] <= {d, en};
        u.q[0] <= 1'b0;
        u.q[3] <= unit_source;
    end

    function automatic logic copy(input logic arg, output logic copied);
        copied = arg;
        return arg;
    endfunction
    function automatic logic nested();
        return copy(1'b1, u.bound);
    endfunction
    logic local_bound, a, b, c;
    always @(posedge clk) if (en) begin
        a <= copy(1'b0, local_bound);
        b <= nested();
        // Both ends of the output binding lie outside this instance.
        c <= proc_pkg::put(u.pkg_bound);
    end

    function automatic logic invert(input logic val);
        return !val;
    endfunction

    initial begin
        if (1'b0)
            if (en) $display(d);
        force held = invert(d);
        release held;
        assign held = invert(en);
    end
endmodule
