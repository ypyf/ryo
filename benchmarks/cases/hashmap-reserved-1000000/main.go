package main

import "fmt"

func main() {
	values := make(map[uint64]uint64, 1_000_000)
	for key := uint64(0); key < 1_000_000; key++ {
		values[key] = key*3 + 1
	}
	fmt.Println(len(values))
}
