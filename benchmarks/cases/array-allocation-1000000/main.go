package main

import (
    "fmt"
    "runtime"
)

func main() {
    values := make([]int64, 0, 1_000_000)
    runtime.KeepAlive(values)
    fmt.Println(1_000_000)
}
