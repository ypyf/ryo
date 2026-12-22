package main

import (
	"bytes"
	"fmt"
	"strings"
)

func main() {
	payload := strings.Repeat("format-", 2)
	var checksum uint64
	var formatted bytes.Buffer
	formatted.Grow(64)
	for value := 0; value < 1_000_000; value++ {
		formatted.Reset()
		fmt.Fprintf(&formatted, "%d:%s:%d\n", value, payload, value*3+1)
		output := formatted.Bytes()
		for index := 0; index < len(output); index++ {
			checksum += uint64(output[index])
		}
	}
	fmt.Println(checksum)
}
