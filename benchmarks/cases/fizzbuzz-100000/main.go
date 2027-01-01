package main

import (
	"fmt"
	"os"
	"time"
)

func main() {
	started := time.Now()
	var total int64
	for n := int64(1); n <= 100_000; n++ {
		if n%15 == 0 {
			total += 3
		} else if n%3 == 0 {
			total += 1
		} else if n%5 == 0 {
			total += 2
		} else {
			total += n
		}
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(total)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
