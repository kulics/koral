package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

// Same workload as main.koral: K LCG-burn items on a W-worker channel pool.
// argv[1]=workers (default: all cores).
func main() {
	workers := runtime.NumCPU()
	if len(os.Args) > 1 {
		workers, _ = strconv.Atoi(os.Args[1])
	}
	const items = 20_000
	const steps = 2_000

	jobs := make(chan int, items)
	var sum int64
	var wg sync.WaitGroup
	wg.Add(workers)
	for w := 0; w < workers; w++ {
		go func() {
			for idx := range jobs {
				s := int64(idx + 1)
				acc := int64(0)
				for k := 0; k < steps; k++ {
					s = (s*1103515245 + 12345) % 2147483648
					acc += s % 97
				}
				atomic.AddInt64(&sum, acc)
			}
			wg.Done()
		}()
	}

	start := time.Now()
	for i := 0; i < items; i++ {
		jobs <- i
	}
	close(jobs)
	wg.Wait()
	elapsed := time.Since(start).Nanoseconds()
	fmt.Printf("RESULT %d %d\n", sum, elapsed)
}
