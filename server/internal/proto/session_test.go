package proto

import (
	"slices"
	"testing"
)

func TestSessionOpenRequestRoundTrip(t *testing.T) {
	body := BuildSessionOpenRequestBody(42)
	authID, err := ParseSessionOpenRequestBody(body)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if authID != 42 {
		t.Fatalf("roundtrip = %d", authID)
	}
}

func TestSessionOpenRequestRejectsInvalidSets(t *testing.T) {
	valid := BuildSessionOpenRequestBody(42)
	for _, body := range [][]byte{
		nil,
		valid[:7],
		append(append([]byte(nil), valid...), 0),
		BuildSessionOpenRequestBody(0),
	} {
		if _, err := ParseSessionOpenRequestBody(body); err == nil {
			t.Fatalf("body %x should be rejected", body)
		}
	}
}

func TestSelectCompactVersion(t *testing.T) {
	cases := []struct {
		client, server []uint16
		selected       uint16
		warning        uint8
	}{
		{[]uint16{0, 1, 2, 3}, []uint16{0, 2, 3, 4}, 3, SessionOpenWarningNone},
		{[]uint16{0, 1, 2, 3}, []uint16{0, 1, 2, 3}, 3, SessionOpenWarningNone},
		{[]uint16{0, 1, 2}, []uint16{0, 1, 2, 3}, 2, SessionOpenWarningNone},
		{[]uint16{0, 1}, []uint16{0, 2}, 0, SessionOpenWarningNoCommon},
		{[]uint16{0, 1, 2, 3}, []uint16{0}, 0, SessionOpenWarningNone},
		{[]uint16{0}, []uint16{0, 2, 3, 4}, 0, SessionOpenWarningNone},
		{[]uint16{0}, []uint16{0}, 0, SessionOpenWarningNone},
	}
	for _, item := range cases {
		selected, warning, err := SelectCompactVersion(item.client, item.server)
		if err != nil || selected != item.selected || warning != item.warning {
			t.Fatalf("SelectCompactVersion(%v, %v) = %d, %d, %v; want %d, %d",
				item.client, item.server, selected, warning, err, item.selected, item.warning)
		}
	}

	for _, sets := range [][2][]uint16{
		{{1, 2}, {0, 1}},
		{{0, 1}, {1, 2}},
		{{0, 2, 1}, {0, 1}},
	} {
		if _, _, err := SelectCompactVersion(sets[0], sets[1]); err == nil {
			t.Fatalf("invalid sets %v / %v should fail", sets[0], sets[1])
		}
	}
}

func TestCompactRenegotiateResponseRoundTrip(t *testing.T) {
	body := BuildCompactRenegotiateResponseBody(1, []uint16{0, 1}, SessionOpenWarningNone)
	selected, versions, warning, err := ParseCompactRenegotiateResponseBody(body)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if selected != 1 || warning != SessionOpenWarningNone || !slices.Equal(versions, []uint16{0, 1}) {
		t.Fatalf("roundtrip = %d, %v, %d", selected, versions, warning)
	}

	body = BuildCompactRenegotiateResponseBody(0, []uint16{0, 1}, SessionOpenWarningNoCommon)
	selected, _, warning, err = ParseCompactRenegotiateResponseBody(body)
	if err != nil || selected != 0 || warning != SessionOpenWarningNoCommon {
		t.Fatalf("warning roundtrip = %d, %d, %v", selected, warning, err)
	}

	for _, invalid := range [][]byte{
		nil,
		body[:3],
		body[:len(body)-1],
		BuildCompactRenegotiateResponseBody(2, []uint16{0, 1}, SessionOpenWarningNone),
		BuildCompactRenegotiateResponseBody(1, []uint16{0, 1}, SessionOpenWarningNoCommon),
		BuildCompactRenegotiateResponseBody(1, []uint16{0, 1}, 2),
	} {
		if _, _, _, err := ParseCompactRenegotiateResponseBody(invalid); err == nil {
			t.Fatalf("body %x should be rejected", invalid)
		}
	}
}
