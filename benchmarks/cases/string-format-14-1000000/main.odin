package main

import "core:fmt"
import "core:strings"

main :: proc() {
    payload := strings.repeat("format-", 2)
    defer delete(payload)
    formatted := strings.builder_make(0, 64)
    defer strings.builder_destroy(&formatted)
    checksum: u64
    for value in 0..<1_000_000 {
        strings.builder_reset(&formatted)
        output := fmt.sbprintf(&formatted, "%d:%s:%d\n", value, payload, value * 3 + 1)
        for index in 0..<len(output) {
            checksum += u64(output[index])
        }
    }
    fmt.println(checksum)
}
