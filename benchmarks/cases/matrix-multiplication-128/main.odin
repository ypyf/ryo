package main

import "core:fmt"

main :: proc() {
    SIZE :: 128
    a, b, c: [SIZE * SIZE]i64
    for row in 0..<SIZE {
        for column in 0..<SIZE {
            a[row * SIZE + column] = i64(row + column + 1)
            b[row * SIZE + column] = i64(row + column + 1)
        }
    }
    for row in 0..<SIZE {
        for column in 0..<SIZE {
            value: i64
            for inner in 0..<SIZE {
                value += a[row * SIZE + inner] * b[inner * SIZE + column]
            }
            c[row * SIZE + column] = value
        }
    }
    total: i64
    for value in c {
        total += value
    }
    fmt.println(total)
}
