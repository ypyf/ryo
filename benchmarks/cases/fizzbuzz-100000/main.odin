package main

import "core:fmt"

main :: proc() {
    total: i64
    for n: i64 = 1; n <= 100_000; n += 1 {
        if n % 15 == 0 {
            total += 3
        } else if n % 3 == 0 {
            total += 1
        } else if n % 5 == 0 {
            total += 2
        } else {
            total += n
        }
    }
    fmt.println(total)
}
