package main

import "core:fmt"

main :: proc() {
    values := make([]i64, 1_000_000)
    defer delete(values)
    for index in 0..<len(values) {
        values[index] = i64(index)
    }
    total: i64
    for value in values {
        total += value
    }
    fmt.println(total)
}
