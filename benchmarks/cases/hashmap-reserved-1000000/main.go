package main

import (
	"fmt"
	"os"
	"time"
)

func main() {
	started := time.Now()
	values := make(map[uint64]uint64, 1_000_000)
	for key := uint64(0); key < 1_000_000; key++ {
		values[key] = key*3 + 1
	}
	result := len(values)
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(result)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
