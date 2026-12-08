(module
  (import "env" "scale" (func $scale (param i32 f64) (result f64)))
  (import "env" "fail" (func $fail))
  (func (export "apply") (param i32 f64) (result f64)
    local.get 0 local.get 1 call $scale)
  (func (export "boom") call $fail))
