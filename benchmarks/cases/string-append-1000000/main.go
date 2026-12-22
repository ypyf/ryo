package main

import (
	"fmt"
	"strings"
)

func main() {
	var text strings.Builder
	for iteration := 0; iteration < 1_000_000; iteration++ {
		text.WriteString("ryo-")
	}

	result := text.String()
	checksum := uint64(len(result))
	for index := 0; index < len(result); index++ {
		checksum += uint64(result[index])
	}
	fmt.Println(checksum)
}
