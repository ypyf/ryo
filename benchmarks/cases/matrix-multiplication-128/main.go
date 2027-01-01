package main

import (
	"fmt"
	"os"
	"time"
)

func main() {
	started := time.Now()
	const size = 128
	var a [size * size]int64
	var b [size * size]int64
	var c [size * size]int64
	for row := 0; row < size; row++ {
		for column := 0; column < size; column++ {
			a[row*size+column] = int64(row + column + 1)
			b[row*size+column] = int64(row + column + 1)
		}
	}
	for row := 0; row < size; row++ {
		for column := 0; column < size; column++ {
			var value int64
			for inner := 0; inner < size; inner++ {
				value += a[row*size+inner] * b[inner*size+column]
			}
			c[row*size+column] = value
		}
	}
	var total int64
	for _, value := range c {
		total += value
	}
	elapsedNS := time.Since(started).Nanoseconds()
	fmt.Println(total)
	fmt.Fprintf(os.Stderr, "go_timer_ns=%d\n", elapsedNS)
}
