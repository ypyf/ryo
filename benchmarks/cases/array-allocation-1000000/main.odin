package main

import "core:fmt"
import "base:intrinsics"

main :: proc() {
    values := non_zero_make([]i64, 1_000_000)
    defer delete(values)

    // Keep the allocation observable without reading uninitialized elements.
    observed: rawptr
    intrinsics.volatile_store(&observed, raw_data(values))

    fmt.println(len(values))
}
