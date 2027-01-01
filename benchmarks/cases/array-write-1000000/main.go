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
	result := values[999_999]
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(result)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
