package main

import "core:fmt"

main :: proc() {
    values := make(map[u64]u64, 1_000_000)
    defer delete(values)
    for key: u64 = 0; key < 1_000_000; key += 1 {
        values[key] = key * 3 + 1
    }
    total: u64
    for key: u64 = 0; key < 1_000_000; key += 1 {
        total += values[key]
    }
    fmt.println(total)
}
