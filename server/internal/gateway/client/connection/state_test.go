package connection

import (
	"sync"
	"testing"
)

func TestStateCloseRollsBackAndFreezesLifecycleFlags(t *testing.T) {
	t.Parallel()

	authState := &State{ID: 1}
	if err := authState.BeginAuth(); err != nil {
		t.Fatalf("begin auth: %v", err)
	}
	authState.Close()
	if authState.PendingAuth() {
		t.Fatal("close left auth in flight")
	}
	if err := authState.FinishAuth(); err == nil {
		t.Fatal("closed auth state accepted finish")
	}
	if err := authState.BeginAuth(); err == nil {
		t.Fatal("closed auth state accepted a new auth")
	}

	openState := &State{ID: 2}
	if err := openState.BeginSessionOpen(); err != nil {
		t.Fatalf("begin session open: %v", err)
	}
	openState.Close()
	if err := openState.FinishSessionOpen(); err == nil {
		t.Fatal("closed open state accepted finish")
	}
	if err := openState.BeginSessionOpen(); err == nil {
		t.Fatal("closed open state accepted a new open")
	}
}

func TestStateSerializesConcurrentLifecycleTransitions(t *testing.T) {
	t.Parallel()

	state := &State{ID: 3}
	var wg sync.WaitGroup
	results := make(chan error, 2)
	start := make(chan struct{})
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			results <- state.BeginAuth()
		}()
	}
	close(start)
	wg.Wait()
	close(results)
	authSuccesses := 0
	for err := range results {
		if err == nil {
			authSuccesses++
		}
	}
	if authSuccesses != 1 {
		t.Fatalf("concurrent auth starts succeeded %d times, want 1", authSuccesses)
	}
	state.FailAuth()

	state = &State{ID: 4}
	start = make(chan struct{})
	results = make(chan error, 2)
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			results <- state.BeginSessionOpen()
		}()
	}
	close(start)
	wg.Wait()
	close(results)
	openSuccesses := 0
	for err := range results {
		if err == nil {
			openSuccesses++
		}
	}
	if openSuccesses != 1 {
		t.Fatalf("concurrent session opens succeeded %d times, want 1", openSuccesses)
	}
	state.FailSessionOpen()

	state = &State{ID: 5}
	start = make(chan struct{})
	authResult := make(chan error, 1)
	openResult := make(chan error, 1)
	wg.Add(2)
	go func() {
		defer wg.Done()
		<-start
		authResult <- state.BeginAuth()
	}()
	go func() {
		defer wg.Done()
		<-start
		openResult <- state.BeginSessionOpen()
	}()
	close(start)
	wg.Wait()
	authErr := <-authResult
	openErr := <-openResult
	if (authErr == nil) == (openErr == nil) {
		t.Fatal("concurrent auth/open transitions did not have exactly one winner")
	}
}
