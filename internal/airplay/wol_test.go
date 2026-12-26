package airplay

import (
	"bytes"
	"net"
	"testing"
)

func TestParseMACFromDeviceID(t *testing.T) {
	tests := []struct {
		input string
		want  string
		ok    bool
	}{
		{"AA:BB:CC:DD:EE:FF", "aa:bb:cc:dd:ee:ff", true},
		{"AA:BB:CC:DD:EE:FF@Living Room", "aa:bb:cc:dd:ee:ff", true},
		{"aabb.ccdd.eeff", "aa:bb:cc:dd:ee:ff", true},
		{"AABBCCDDEEFF", "aa:bb:cc:dd:ee:ff", true},
		{"no-mac-here", "", false},
		{"AA:BB:CC", "", false},
	}
	for _, tc := range tests {
		mac, err := ParseMACFromDeviceID(tc.input)
		if tc.ok && err != nil {
			t.Fatalf("ParseMACFromDeviceID(%q) unexpected error: %v", tc.input, err)
		}
		if !tc.ok {
			if err == nil {
				t.Fatalf("ParseMACFromDeviceID(%q) = %v, want error", tc.input, mac)
			}
			continue
		}
		if mac.String() != tc.want {
			t.Fatalf("ParseMACFromDeviceID(%q) = %s, want %s", tc.input, mac, tc.want)
		}
	}
}

func TestBuildMagicPacket(t *testing.T) {
	mac, err := net.ParseMAC("aa:bb:cc:dd:ee:ff")
	if err != nil {
		t.Fatal(err)
	}
	packet, err := BuildMagicPacket(mac)
	if err != nil {
		t.Fatal(err)
	}
	if len(packet) != 102 {
		t.Fatalf("packet length = %d, want 102", len(packet))
	}
	if !bytes.Equal(packet[:6], []byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}) {
		t.Fatal("missing 6-byte FF preamble")
	}
	for i := 0; i < 16; i++ {
		if !bytes.Equal(packet[6+i*6:6+(i+1)*6], mac) {
			t.Fatalf("MAC repetition %d mismatch", i)
		}
	}
	if _, err := BuildMagicPacket(net.HardwareAddr{1, 2, 3}); err == nil {
		t.Fatal("expected error for non-6-byte MAC")
	}
}
