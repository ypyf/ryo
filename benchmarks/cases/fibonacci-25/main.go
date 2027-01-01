package main

import (
	"fmt"
	"os"
	"time"
)

func fib(n int64) int64 {
	if n <= 1 {
		return n
	}
	return fib(n-1) + fib(n-2)
}

func main() {
	started := time.Now()
	result := fib(25)
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(result)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
