package main

import (
	"fmt"
	"os"
	"strings"
	"time"
)

func main() {
	started := time.Now()
	text := strings.Repeat("Ryo UTF-8: café, 東京, 😀-", 256)
	var checksum uint64
	for repeat := 0; repeat < 10_000; repeat++ {
		for _, character := range text {
			checksum += uint64(character)
		}
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(checksum)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
