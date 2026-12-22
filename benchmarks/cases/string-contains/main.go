package main

import (
	"fmt"
	"strings"
)

func main() {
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
	fmt.Println(matches)
}
