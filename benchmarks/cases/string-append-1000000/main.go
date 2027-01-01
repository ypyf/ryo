package main

import (
	"fmt"
	"os"
	"strings"
	"time"
)

func main() {
	started := time.Now()
	var text strings.Builder
	for iteration := 0; iteration < 1_000_000; iteration++ {
		text.WriteString("ryo-")
	}

	result := text.String()
	checksum := uint64(len(result))
	for index := 0; index < len(result); index++ {
		checksum += uint64(result[index])
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(checksum)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
