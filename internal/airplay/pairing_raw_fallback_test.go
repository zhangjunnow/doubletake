package airplay

import (
	"errors"
	"fmt"
	"testing"
)

func TestLooksLikeRawEd25519PublicKey(t *testing.T) {
	raw := make([]byte, 32)
	for i := range raw {
		raw[i] = byte(i*7 + 3)
	}
	if !looksLikeRawEd25519PublicKey(raw) {
		t.Fatal("expected raw 32-byte Ed25519 public key to be recognized")
	}
	if looksLikeRawEd25519PublicKey(raw[:31]) {
		t.Fatal("31-byte response must not be treated as raw public key")
	}
	tlvM2 := tlv8EncodeOrdered([]tlv8Item{
		{Tag: tlvState, Value: []byte{0x02}},
		{Tag: tlvSalt, Value: raw[:16]},
	})
	if looksLikeRawEd25519PublicKey(tlvM2) {
		t.Fatal("TLV8 M2 must not be treated as raw public key")
	}
}

func TestIsUnsupportedHAPPairSetupRawResponse(t *testing.T) {
	err := fmt.Errorf("pair-setup: %w", &pairSetupM1Error{err: errRawPairSetupResponse})
	if !isUnsupportedHAPPairSetup(err) {
		t.Fatalf("expected raw pair-setup response to trigger HAP fallback, got %v", err)
	}
	if isUnsupportedHAPPairSetup(errors.New("M2: missing server public key")) {
		t.Fatal("unwrapped M2 parse error must not trigger HAP fallback")
	}
}
