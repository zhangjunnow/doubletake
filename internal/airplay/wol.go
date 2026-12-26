package airplay

import (
	"fmt"
	"net"
	"strings"
)

// ParseMACFromDeviceID extracts a 6-byte Ethernet MAC from an AirPlay device ID
// or mDNS instance name (e.g. "AA:BB:CC:DD:EE:FF" or "AA:BB:CC:DD:EE:FF@Living Room").
// Returns an error when no valid MAC is present; tvOS 18+ hides MAC addresses.
func ParseMACFromDeviceID(id string) (net.HardwareAddr, error) {
	hexPart := id
	if at := strings.IndexByte(hexPart, '@'); at >= 0 {
		hexPart = hexPart[:at]
	}
	var cleaned strings.Builder
	for _, r := range hexPart {
		switch {
		case r >= '0' && r <= '9', r >= 'a' && r <= 'f', r >= 'A' && r <= 'F':
			cleaned.WriteRune(r)
		case r == ':' || r == '-' || r == '.':
			// separator
		default:
			return nil, fmt.Errorf("no MAC address in %q", id)
		}
	}
	raw := cleaned.String()
	if len(raw) != 12 {
		return nil, fmt.Errorf("no 6-byte MAC address in %q", id)
	}
	mac, err := net.ParseMAC(strings.ToLower(raw[:2] + ":" + raw[2:4] + ":" + raw[4:6] + ":" + raw[6:8] + ":" + raw[8:10] + ":" + raw[10:12]))
	if err != nil {
		return nil, fmt.Errorf("invalid MAC in %q: %w", id, err)
	}
	return mac, nil
}

// BuildMagicPacket returns the Wake-on-LAN magic packet: 6 bytes of 0xFF
// followed by the target MAC repeated 16 times (102 bytes total).
func BuildMagicPacket(mac net.HardwareAddr) ([]byte, error) {
	if len(mac) != 6 {
		return nil, fmt.Errorf("magic packet requires a 6-byte MAC, got %d bytes", len(mac))
	}
	packet := make([]byte, 6+16*len(mac))
	for i := 0; i < 6; i++ {
		packet[i] = 0xff
	}
	for i := 0; i < 16; i++ {
		copy(packet[6+i*len(mac):], mac)
	}
	return packet, nil
}

// SendWakeOnLAN broadcasts a magic packet on UDP port 9 (the standard
// Wake-on-LAN discard port). It is a best-effort nudge for TVs with network
// standby enabled; devices that are fully powered off or hide their MAC
// (tvOS 18+) simply ignore it.
func SendWakeOnLAN(mac net.HardwareAddr) error {
	packet, err := BuildMagicPacket(mac)
	if err != nil {
		return err
	}
	conn, err := net.Dial("udp4", "255.255.255.255:9")
	if err != nil {
		return fmt.Errorf("open WOL socket: %w", err)
	}
	defer conn.Close()
	if _, err := conn.Write(packet); err != nil {
		return fmt.Errorf("send WOL magic packet: %w", err)
	}
	return nil
}
