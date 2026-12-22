package experiment

import (
	"testing"

	"yumedisk/compact"
)

func noise(len int) []byte {
	out := make([]byte, len)
	state := uint32(0x12345678)
	for i := range out {
		state = state*1664525 + 1013904223
		out[i] = byte(state >> 24)
	}
	return out
}

func counter(len int) []byte {
	out := make([]byte, len)
	for index := 0; index < len/4; index++ {
		value := uint32(36793 + index)
		out[index*4] = byte(value)
		out[index*4+1] = byte(value >> 8)
		out[index*4+2] = byte(value >> 16)
		out[index*4+3] = byte(value >> 24)
	}
	return out
}

func striped(len int) []byte {
	out := make([]byte, len)
	for i := range out {
		out[i] = 0x11
	}
	state := uint32(1)
	for index := 0; index < len; index += 8 {
		state = state*1103515245 + 12345
		value := byte(state >> 16)
		if value == 0 {
			value = 1
		}
		out[index] = value
	}
	return out
}

func TestSameHistoryPicksTheSameCodecs(t *testing.T) {
	left := runScript(NewRegionPolicy())
	right := runScript(NewRegionPolicy())
	if len(left) != len(right) {
		t.Fatalf("len %d %d", len(left), len(right))
	}
	for i := range left {
		if left[i] != right[i] {
			t.Fatalf("step %d: %d vs %d", i, left[i], right[i])
		}
	}
}

func runScript(policy *RegionPolicy) []byte {
	payload := noise(4096)
	steps := []struct {
		offset  uint64
		encoded int
	}{
		{0, len(payload)},
		{4096, len(payload)},
		{8192, 100},
		{12288, len(payload)},
	}
	var choices []byte
	for _, step := range steps {
		encodedLen := step.encoded
		choices = append(choices, policy.SelectWith(step.offset, payload, compact.ProfileBalanced, func(byte, []byte) int {
			return encodedLen
		}))
	}
	return choices
}

func TestIncompressibleFailureBacksOffThenSuccessClearsIt(t *testing.T) {
	payload := noise(4096)
	if LooksLikeTable(payload) {
		t.Fatal("noise looked like a table")
	}
	policy := NewRegionPolicy()
	calls := 0
	first := policy.SelectWith(0, payload, compact.ProfileBalanced, func(code byte, _ []byte) int {
		if code != compact.CodecZstd1 {
			t.Fatalf("probe code %d", code)
		}
		calls++
		return len(payload)
	})
	if first != compact.CodecRaw || calls != 1 || policy.SkipLeft(0) != 1 {
		t.Fatalf("first=%d calls=%d skip=%d", first, calls, policy.SkipLeft(0))
	}

	skipped := policy.SelectWith(4096, payload, compact.ProfileBalanced, func(byte, []byte) int {
		calls++
		return len(payload)
	})
	if skipped != compact.CodecRaw || calls != 1 || policy.SkipLeft(0) != 0 {
		t.Fatalf("skipped=%d calls=%d skip=%d", skipped, calls, policy.SkipLeft(0))
	}

	again := policy.SelectWith(8192, payload, compact.ProfileBalanced, func(byte, []byte) int {
		calls++
		return len(payload)
	})
	if again != compact.CodecRaw || calls != 2 || policy.SkipLeft(0) != 2 {
		t.Fatalf("again=%d calls=%d skip=%d", again, calls, policy.SkipLeft(0))
	}

	saved := policy.SelectWith(1<<20, payload, compact.ProfileBalanced, func(byte, []byte) int { return 100 })
	if saved != compact.CodecZstd1 || policy.SkipLeft(0) != 2 {
		t.Fatalf("other region saved=%d skip=%d", saved, policy.SkipLeft(0))
	}

	solid := make([]byte, 4096)
	for i := range solid {
		solid[i] = 0x7
	}
	if got := policy.SelectWith(0, solid, compact.ProfileBalanced, func(byte, []byte) int { return 1 }); got != compact.CodecSolidByte || policy.SkipLeft(0) != 0 {
		t.Fatalf("solid=%d skip=%d", got, policy.SkipLeft(0))
	}
}

func TestTableFailureDoesNotArmBackoff(t *testing.T) {
	payload := counter(4096)
	if !LooksLikeTable(payload) {
		t.Fatal("counter was not a table")
	}
	policy := NewRegionPolicy()
	calls := 0
	for _, offset := range []uint64{0, 4096} {
		choice := policy.SelectWith(offset, payload, compact.ProfileBalanced, func(byte, []byte) int {
			calls++
			return len(payload)
		})
		if choice != compact.CodecRaw {
			t.Fatalf("offset %d code %d", offset, choice)
		}
	}
	if calls != 2 || policy.SkipLeft(0) != 0 {
		t.Fatalf("calls=%d skip=%d", calls, policy.SkipLeft(0))
	}
}

func TestTableWindowIsNotSuppressedByEarlierFailure(t *testing.T) {
	random := noise(4096)
	table := counter(4096)
	policy := NewRegionPolicy()
	if got := policy.SelectWith(0, random, compact.ProfileBalanced, func(byte, []byte) int { return len(random) }); got != compact.CodecRaw || policy.SkipLeft(0) != 1 {
		t.Fatalf("random=%d skip=%d", got, policy.SkipLeft(0))
	}
	calls := 0
	choice := policy.SelectWith(4096, table, compact.ProfileBalanced, func(byte, []byte) int {
		calls++
		return len(table)
	})
	if choice != compact.CodecRaw || calls != 1 || policy.SkipLeft(0) != 1 {
		t.Fatalf("table=%d calls=%d skip=%d", choice, calls, policy.SkipLeft(0))
	}
}

func TestBackoffCapsAt128(t *testing.T) {
	payload := noise(4096)
	policy := NewRegionPolicy()
	guard := 0
	for {
		for policy.SkipLeft(0) > 0 {
			policy.SelectWith(0, payload, compact.ProfileBalanced, func(byte, []byte) int {
				t.Fatal("skip must not encode")
				return 0
			})
			guard++
		}
		policy.SelectWith(0, payload, compact.ProfileBalanced, func(byte, []byte) int { return len(payload) })
		guard++
		if guard > 10000 {
			t.Fatal("backoff did not reach the cap")
		}
		if policy.SkipLeft(0) == BackoffCap {
			break
		}
	}
	for policy.SkipLeft(0) > 0 {
		policy.SelectWith(0, payload, compact.ProfileBalanced, func(byte, []byte) int {
			t.Fatal("skip must not encode")
			return 0
		})
	}
	policy.SelectWith(0, payload, compact.ProfileCPU, func(byte, []byte) int { return len(payload) })
	if policy.SkipLeft(0) != BackoffCap {
		t.Fatalf("skip %d", policy.SkipLeft(0))
	}
}

func TestShortPayloadDoesNotTrainTheRegion(t *testing.T) {
	payload := noise(512)
	policy := NewRegionPolicy()
	calls := 0
	if got := policy.SelectWith(0, payload, compact.ProfileBalanced, func(byte, []byte) int {
		calls++
		return 1
	}); got != compact.CodecRaw || calls != 0 || policy.SkipLeft(0) != 0 {
		t.Fatalf("got=%d calls=%d skip=%d", got, calls, policy.SkipLeft(0))
	}
}

func TestKlauspostDenseChainMissesFloorAndDoesNotBackoff(t *testing.T) {
	encoder, err := compact.NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	chain := counter(4096)
	if !LooksLikeTable(chain) {
		t.Fatal("chain was not a table")
	}
	policy := NewRegionPolicy()
	calls := 0
	for _, offset := range []uint64{0, 4096} {
		choice := policy.SelectWith(offset, chain, compact.ProfileBalanced, func(code byte, input []byte) int {
			calls++
			body, encodeErr := encoder.Encode(code, input)
			if encodeErr != nil {
				t.Fatal(encodeErr)
			}
			return len(body)
		})
		if choice != compact.CodecRaw {
			t.Fatalf("offset %d: klauspost fast encoder should miss the floor, got %d", offset, choice)
		}
	}
	if calls != 2 || policy.SkipLeft(0) != 0 {
		t.Fatalf("calls=%d skip=%d", calls, policy.SkipLeft(0))
	}

	sample := striped(32 * 1024)
	if LooksLikeTable(sample) {
		t.Fatal("striped sample looked like a table")
	}
	choice := policy.SelectWith(0, sample, compact.ProfileBalanced, func(code byte, input []byte) int {
		body, encodeErr := encoder.Encode(code, input)
		if encodeErr != nil {
			t.Fatal(encodeErr)
		}
		return len(body)
	})
	if choice == compact.CodecRaw || policy.SkipLeft(0) != 0 {
		t.Fatalf("striped=%d skip=%d", choice, policy.SkipLeft(0))
	}
}

func TestIncompressibleNoiseBacksOff(t *testing.T) {
	encoder, err := compact.NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	policy := NewRegionPolicy()
	sample := noise(32 * 1024)
	if compact.Classify(sample) != compact.ClassIncompressible {
		t.Fatalf("class %s", compact.Classify(sample))
	}
	choice := policy.SelectWith(0, sample, compact.ProfileBalanced, func(code byte, input []byte) int {
		body, encodeErr := encoder.Encode(code, input)
		if encodeErr != nil {
			t.Fatal(encodeErr)
		}
		return len(body)
	})
	if choice != compact.CodecRaw || policy.SkipLeft(0) != 1 {
		t.Fatalf("noise=%d skip=%d", choice, policy.SkipLeft(0))
	}
}
