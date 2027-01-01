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
	var total uint64
	for key := uint64(0); key < 1_000_000; key++ {
		total += values[key]
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(total)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
