package main

import "fmt"

func main() {
    values := make([]int64, 1_000_000)
    for i := 0; i < len(values); i++ {
        values[i] = int64(i)
    }
    var total int64
    for _, value := range values {
        total += value
    }
    fmt.Println(total)
}
