package main

import (
	"fmt"
	"runtime"
	"sync"
)

func tree(depth int) int {
	if depth == 0 {
		return 1
	}
	var wg sync.WaitGroup
	wg.Add(4)
	results := [4]int{}
	for i := 0; i < 4; i++ {
		go func(i int) {
			defer wg.Done()
			results[i] = tree(depth - 1)
		}(i)
	}
	wg.Wait()
	return results[0] + results[1] + results[2] + results[3]
}

func main() {
	runtime.GOMAXPROCS(4)
	fmt.Println("leaves", tree(8))
}
