package main

import "fmt"

func main() {
    values := make(map[uint64]uint64, 100_000)
    for key := uint64(0); key < 100_000; key++ {
        values[key] = key*3 + 1
    }
    var total uint64
    for key := uint64(0); key < 100_000; key++ {
        total += values[key]
    }
    fmt.Println(total)
}
