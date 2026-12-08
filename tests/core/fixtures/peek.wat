(module
  (import "env" "peek" (func $peek (param i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "hi!")
  (func (export "go") (result i32)
    (call $peek (i32.const 16) (i32.const 3))))
