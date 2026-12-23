package main

import "core:fmt"
import "core:strings"

main :: proc() {
    text := strings.repeat("ryo-benchmark-", 512)
    defer delete(text)
    matches: u64
    for query in 0..<10_000 {
        needle := "benchmark" if query % 2 == 0 else "not-present"
        if strings.contains(text, needle) {
            matches += 1
        }
    }
    fmt.println(matches)
}
