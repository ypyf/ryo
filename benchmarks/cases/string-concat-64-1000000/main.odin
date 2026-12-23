package main

import "core:fmt"
import "core:strings"

main :: proc() {
    left := strings.repeat("LEFT----", 4)
    defer delete(left)
    right := strings.repeat("RIGHT---", 4)
    defer delete(right)
    total: u64
    for iteration in 0..<1_000_000 {
        joined := strings.concatenate({left, right})
        total += u64(len(joined)) + u64(joined[iteration % len(joined)])
        delete(joined)
    }
    fmt.println(total)
}
