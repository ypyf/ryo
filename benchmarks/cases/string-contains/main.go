package main

import (
	"fmt"
	"os"
	"strings"
	"time"
)

func main() {
	started := time.Now()
	text := strings.Repeat("ryo-benchmark-", 512)
	var matches uint64
	for query := 0; query < 10_000; query++ {
		needle := "not-present"
		if query%2 == 0 {
			needle = "benchmark"
		}
		if strings.Contains(text, needle) {
			matches++
		}
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(matches)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
