package main

import (
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

// Same workload as main.koral: 10k goroutine spawns joined through a
// WaitGroup, each body one atomic add of its own index. Checksum N*N.
//
// Parity contract: ONE core. The Koral row is a single cooperative group
// (bodies never migrate and run serially on one thread), so Go is pinned to
// GOMAXPROCS(1) -- this row measures the create+run+destroy MACHINERY per
// lightweight body, not parallel fan-out (that is the fanout case).
func main() {
	runtime.GOMAXPROCS(1)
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
