package main

import "core:fmt"
import "core:strings"

main :: proc() {
    text := strings.repeat("Ryo UTF-8: café, 東京, 😀-", 256)
    defer delete(text)
    checksum: u64
    for _ in 0..<10_000 {
        for character in text {
            checksum += u64(character)
        }
    }
    fmt.println(checksum)
}
