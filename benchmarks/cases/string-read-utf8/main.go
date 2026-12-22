package main

import (
	"fmt"
	"strings"
)

func main() {
	text := strings.Repeat("Ryo UTF-8: café, 東京, 😀-", 256)
	var checksum uint64
	for repeat := 0; repeat < 10_000; repeat++ {
		for _, character := range text {
			checksum += uint64(character)
		}
	}
	fmt.Println(checksum)
}
