package main

import (
	"fmt"
	"strings"
)

func main() {
	left := strings.Repeat("LEFT----", 4)
	right := strings.Repeat("RIGHT---", 4)
	var total uint64
	for iteration := 0; iteration < 1_000_000; iteration++ {
		joined := left + right
		total += uint64(len(joined)) + uint64(joined[iteration%len(joined)])
	}
	fmt.Println(total)
}
