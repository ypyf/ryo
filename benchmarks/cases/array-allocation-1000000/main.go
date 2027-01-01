package main

import (
	"fmt"
	"os"
	"runtime"
	"time"
)

func main() {
	started := time.Now()
	values := make([]int64, 0, 1_000_000)
	runtime.KeepAlive(values)
	result := cap(values)
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(result)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
