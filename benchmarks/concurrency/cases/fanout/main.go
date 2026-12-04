package main

import (
	"fmt"
	"sync"
	"sync/atomic"
	"time"
)

// Idiomatic fan-out: 10k goroutines -- Go's M:N shape, the direct analog of
// the Koral TaskPool row. Checksum N*N.
func main() {
	const n = 10_000
	var wg sync.WaitGroup
	var sum int64
	wg.Add(n)
	start := time.Now()
	for i := 0; i < n; i++ {
		go func(i int) {
			atomic.AddInt64(&sum, int64(i*2+1))
			wg.Done()
		}(i)
	}
	wg.Wait()
	elapsed := time.Since(start).Nanoseconds()
	fmt.Printf("RESULT %d %d\n", sum, elapsed)
}
