package main

import (
	"fmt"
	"time"
)

// Same workload as main.koral: two goroutines ping-pong 20k tokens over a
// pair of unbuffered channels. Checksum = sum of the round tokens.
func main() {
	const rounds = 20_000
	ping := make(chan int)
	pong := make(chan int)
	start := time.Now()
	go func() {
		for i := 0; i < rounds; i++ {
			v := <-ping
			pong <- v
		}
	}()
	sum := 0
	for i := 0; i < rounds; i++ {
		ping <- i
		v := <-pong
		sum += v
	}
	elapsed := time.Since(start).Nanoseconds()
	fmt.Printf("RESULT %d %d\n", sum, elapsed)
}
