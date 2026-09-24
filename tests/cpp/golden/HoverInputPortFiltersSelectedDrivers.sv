
  module leaf(
      input logic [1:0] packed_bit,
      input logic [1:0] ascending_range,
      input logic [1:0] array_element,
      input logic [1:0] packed_field,
      input logic [1:0] unpacked_field,
      input logic [1:0] dynamic_bit
  );
  endmodule

  module top;
      logic [1:0] bits;
      assign bits[0] = '0;
      assign bits[1] = '1;

      logic [0:3] ascending;
      assign ascending[0:1] = '0;
      assign ascending[2:3] = '1;

      logic [1:0] array_value [2];
      assign array_value[0] = '0;
      assign array_value[1] = '1;

      struct packed { logic [1:0] first, second; } packed_record;
      assign packed_record.first = '0;
      assign packed_record.second = '1;

      struct { logic [1:0] first, second; } unpacked_record;
      assign unpacked_record.first = '0;
      assign unpacked_record.second = '1;

      logic index;
      leaf u(
          .packed_bit(bits[0]),
//         ^^^^^^^^^^ Ref ->
// **Input Net** `packed_bit` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] packed_bit`
// ---
// Driven via port from `leaf u` at [test.sv:35:9](<file:///test.sv#L35,9>)
// `.packed_bit(bits[0])`
// driven by continuous assignment for `top.bits` at [test.sv:14:5](<file:///test.sv#L14,5>)
// `assign bits[0] = '0;`
          .ascending_range(ascending[0:1]),
//         ^^^^^^^^^^^^^^^ Ref ->
// **Input Net** `ascending_range` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] ascending_range`
// ---
// Driven via port from `leaf u` at [test.sv:36:9](<file:///test.sv#L36,9>)
// `.ascending_range(ascending[0:1])`
// driven by continuous assignment for `top.ascending` at [test.sv:18:5](<file:///test.sv#L18,5>)
// `assign ascending[0:1] = '0;`
          .array_element(array_value[0]),
//         ^^^^^^^^^^^^^ Ref ->
// **Input Net** `array_element` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] array_element`
// ---
// Driven via port from `leaf u` at [test.sv:37:9](<file:///test.sv#L37,9>)
// `.array_element(array_value[0])`
// driven by continuous assignment for `top.array_value` at [test.sv:22:5](<file:///test.sv#L22,5>)
// `assign array_value[0] = '0;`
          .packed_field(packed_record.first),
//         ^^^^^^^^^^^^ Ref ->
// **Input Net** `packed_field` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] packed_field`
// ---
// Driven via port from `leaf u` at [test.sv:38:9](<file:///test.sv#L38,9>)
// `.packed_field(packed_record.first)`
// driven by continuous assignment for `top.packed_record` at [test.sv:26:5](<file:///test.sv#L26,5>)
// `assign packed_record.first = '0;`
          .unpacked_field(unpacked_record.first),
//         ^^^^^^^^^^^^^^ Ref ->
// **Input Net** `unpacked_field` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] unpacked_field`
// ---
// Driven via port from `leaf u` at [test.sv:39:9](<file:///test.sv#L39,9>)
// `.unpacked_field(unpacked_record.first)`
// driven by continuous assignment for `top.unpacked_record` at [test.sv:30:5](<file:///test.sv#L30,5>)
// `assign unpacked_record.first = '0;`
          .dynamic_bit(array_value[0][index])
//         ^^^^^^^^^^^ Ref ->
// **Input Net** `dynamic_bit` in `leaf`
// Type: `logic[1:0]`
// Width: `2`
// ---
// `input logic [1:0] dynamic_bit`
// ---
// Driven via port from `leaf u` at [test.sv:40:9](<file:///test.sv#L40,9>)
// `.dynamic_bit(array_value[0][index])`
// driven by continuous assignment for `top.array_value` at [test.sv:22:5](<file:///test.sv#L22,5>)
// `assign array_value[0] = '0;`
      );
  endmodule
