package main

import "core:fmt"
import "core:strings"

main :: proc() {
    text := strings.builder_make()
    defer strings.builder_destroy(&text)
    for _ in 0..<1_000_000 {
        strings.write_string(&text, "ryo-")
    }
    result := strings.to_string(text)
    checksum := u64(len(result))
    for index in 0..<len(result) {
        checksum += u64(result[index])
    }
    fmt.println(checksum)
}
