package main

import (
	"fmt"
	"os"
	"time"
)

func main() {
	started := time.Now()
	values := make([]int64, 1_000_000)
	for i := 0; i < len(values); i++ {
		values[i] = int64(i)
	}
	var total int64
	for _, value := range values {
		total += value
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(total)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
