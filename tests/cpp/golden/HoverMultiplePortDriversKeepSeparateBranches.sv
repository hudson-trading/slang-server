
  module source #(parameter int WIDTH = 1)(output logic data = 1'b1);
  endmodule

  module top;
      wire value;
//         ^^^^^ Ref ->
// **Net** `value` in `top`
// Type: `logic`
// ---
// `wire value;`
// ---
// Driven via port from `source second` at [test.sv:8:32](<file:///test.sv#L8,32>)
// `value`
// driven by initializer for `top.second.data` at [test.sv:2:42](<file:///test.sv#L2,42>)
// `output logic data = 1'b1`
// ---
// Also driven via port from `source first` at [test.sv:7:31](<file:///test.sv#L7,31>)
// `.data(value)`
// driven by initializer for `top.first.data` at [test.sv:2:42](<file:///test.sv#L2,42>)
// `output logic data = 1'b1`
      source #(.WIDTH(1)) first(.data(value));
      source #(.WIDTH(2)) second(value);
  endmodule
