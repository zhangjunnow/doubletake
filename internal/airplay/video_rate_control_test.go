package airplay

import (
	"reflect"
	"testing"
	"time"
)

type fakeCaptureRuntimeController struct {
	bitrates []int
	frames   []int
	keys     int
}

func (f *fakeCaptureRuntimeController) setBitrateKbps(value int) error {
	f.bitrates = append(f.bitrates, value)
	return nil
}

func (f *fakeCaptureRuntimeController) setFrameRate(value int) error {
	f.frames = append(f.frames, value)
	return nil
}

func (f *fakeCaptureRuntimeController) requestKeyFrame() error {
	f.keys++
	return nil
}

func (*fakeCaptureRuntimeController) stop() {}

func TestVideoRateControllerHoldsCeilingWithoutCongestion(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	var state videoRateState
	controller := newVideoRateController(runtime, 12_000, 60, func(current videoRateState) { state = current })
	receiver := controller.attachReceiver()
	now := time.Now()
	// The delivery-rate estimate is application-limited for a screen stream:
	// it mirrors whatever the encoder currently sends. On a healthy network it
	// must NOT ratchet quality down; the configured ceiling holds.
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 8_000_000,
	})
	if len(runtime.bitrates) != 0 {
		t.Fatalf("healthy-network estimate changed bitrate: %v", runtime.bitrates)
	}
	if state.bitrateKbps != 12_000 || state.estimatedBandwidthKbps != 8000 || state.receivers != 1 {
		t.Fatalf("published state = %+v", state)
	}

	// A real congestion signal sustained across two telemetry windows backs
	// off once toward the path allocation.
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(time.Second), CongestionWindowRateBps: 8_000_000, WriteDuration: videoSlowWrite,
	})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(time.Second + videoTelemetryInterval), CongestionWindowRateBps: 8_000_000, WriteDuration: videoSlowWrite,
	})
	if !reflect.DeepEqual(runtime.bitrates, []int{6000}) {
		t.Fatalf("bitrate changes = %v, want congestion backoff to 75%% of the 8 Mbit/s path", runtime.bitrates)
	}
}

func TestVideoRateControllerUsesWeakestSharedReceiverAndRecovers(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 9000, 30, nil)
	fast := controller.attachReceiver()
	slow := controller.attachReceiver()
	now := time.Now()
	controller.observe(fast, videoTransportMetrics{At: now, CongestionWindowRateBps: 8_000_000})
	// The slow path is genuinely congested (slow writes across two telemetry
	// windows) and also the weakest bandwidth estimate; the controller must
	// follow the weaker receiver.
	controller.observe(slow, videoTransportMetrics{At: now, CongestionWindowRateBps: 2_000_000, WriteDuration: videoSlowWrite})
	controller.observe(slow, videoTransportMetrics{
		At: now.Add(videoTelemetryInterval), CongestionWindowRateBps: 2_000_000, WriteDuration: videoSlowWrite,
	})
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 1500 {
		t.Fatalf("shared bitrate = %d, want weakest path allocation 1500", got)
	}

	controller.detachReceiver(slow)
	controller.observe(fast, videoTransportMetrics{
		At: now.Add(videoRecoveryHold + time.Second), CongestionWindowRateBps: 8_000_000,
	})
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 1875 {
		t.Fatalf("first bounded recovery bitrate = %d, want 1875", got)
	}
}

func TestVideoRateControllerBacksOffOnRetransmission(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 8_000_000, BytesAcked: 10_000, BytesRetransmitted: 10,
	})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(videoTelemetryInterval), CongestionWindowRateBps: 8_000_000,
		BytesAcked: 60_000, BytesRetransmitted: 5010,
	})
	if !reflect.DeepEqual(runtime.bitrates, []int{4500}) {
		t.Fatalf("bitrate changes = %v, want a single 25%% congestion backoff", runtime.bitrates)
	}
}

func TestVideoRateControllerRecoversFromPortableSlowWrite(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	controller.observe(receiver, videoTransportMetrics{
		At: now, WriteDuration: videoSlowWrite,
	})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(videoTelemetryInterval), WriteDuration: videoSlowWrite,
	})
	if !reflect.DeepEqual(runtime.bitrates, []int{4500}) {
		t.Fatalf("bitrate changes = %v, want a single 25%% slow-write backoff", runtime.bitrates)
	}

	// Platforms without TCP_INFO still provide periodic write observations. A
	// healthy interval starts the smooth recovery ramp: one 25% step per
	// telemetry tick toward the configured ceiling.
	controller.observe(receiver, videoTransportMetrics{At: now.Add(2 * videoTelemetryInterval)})
	controller.observe(receiver, videoTransportMetrics{At: now.Add(2*videoTelemetryInterval + videoRecoveryHold)})
	if !reflect.DeepEqual(runtime.bitrates, []int{4500, 5625, 6000}) {
		t.Fatalf("bitrate changes = %v, want smooth recovery ramp", runtime.bitrates)
	}
}

func TestVideoRateControllerPreservesCountersAcrossTelemetryGap(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 8_000_000,
		BytesAcked: 10_000, BytesRetransmitted: 100_000,
	})

	// A socket-metrics failure still supplies a healthy write observation, but
	// must not replace cumulative TCP counters with zero.
	controller.observe(receiver, videoTransportMetrics{At: now.Add(videoTelemetryInterval)})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(2 * videoTelemetryInterval), CongestionWindowRateBps: 8_000_000,
		BytesAcked: 60_000, BytesRetransmitted: 100_000,
	})
	if len(runtime.bitrates) != 0 {
		t.Fatalf("unchanged retransmission counter after telemetry gap changed bitrate: %v", runtime.bitrates)
	}
}

func TestVideoRateControllerIgnoresNormalSmallSendBufferOccupancy(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 4147, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	for sample := 0; sample < 4; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At:                      now.Add(time.Duration(sample) * videoTelemetryInterval),
			CongestionWindowRateBps: 100_000_000,
			BytesAcked:              uint64(sample+1) * 50_000,
			BytesRetransmitted:      uint64(sample),
			NotSentBytes:            64 << 10,
		})
	}
	if len(runtime.bitrates) != 0 {
		t.Fatalf("normal 64 KiB send-buffer occupancy changed bitrate: %v", runtime.bitrates)
	}
}

func TestVideoRateControllerBacksOffOnPersistentGrowingQueue(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	for sample, queued := range []uint32{180 << 10, 190 << 10, 200 << 10} {
		controller.observe(receiver, videoTransportMetrics{
			At:                      now.Add(time.Duration(sample) * videoTelemetryInterval),
			CongestionWindowRateBps: 8_000_000,
			NotSentBytes:            queued,
		})
	}
	if !reflect.DeepEqual(runtime.bitrates, []int{4500}) {
		t.Fatalf("bitrate changes = %v, want persistent-queue backoff", runtime.bitrates)
	}
}

func TestVideoRateControllerBacksOffOnPersistentQueueDelay(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 20_000_000,
		RoundTripTime: 2 * time.Millisecond, MinimumRoundTripTime: 2 * time.Millisecond,
	})
	for sample := 1; sample <= videoQueueDelaySamples; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), CongestionWindowRateBps: 20_000_000,
			RoundTripTime: 13 * time.Millisecond, MinimumRoundTripTime: 2 * time.Millisecond,
		})
	}
	if !reflect.DeepEqual(runtime.bitrates, []int{4500}) {
		t.Fatalf("bitrate changes = %v, want persistent queue-delay backoff", runtime.bitrates)
	}
}

func TestVideoRateControllerIgnoresSingleQueueDelaySpike(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 6000, 30, nil)
	receiver := controller.attachReceiver()
	now := time.Now()
	for sample, rtt := range []time.Duration{2 * time.Millisecond, 20 * time.Millisecond, 3 * time.Millisecond, 20 * time.Millisecond} {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), CongestionWindowRateBps: 20_000_000,
			RoundTripTime: rtt, MinimumRoundTripTime: 2 * time.Millisecond,
		})
	}
	if len(runtime.bitrates) != 0 {
		t.Fatalf("isolated queue-delay spikes changed bitrate: %v", runtime.bitrates)
	}
}

func TestAppleVideoFrameRateTiers(t *testing.T) {
	tests := []struct {
		bandwidth uint64
		maximum   int
		want      int
	}{
		{499_999, 60, 10},
		{500_000, 60, 20},
		{999_999, 60, 20},
		{1_000_000, 60, 30},
		{3_999_999, 60, 30},
		{4_000_000, 60, 60},
		{4_000_000, 30, 30},
	}
	for _, test := range tests {
		if got := appleVideoFrameRate(test.bandwidth, test.maximum); got != test.want {
			t.Errorf("appleVideoFrameRate(%d, %d) = %d, want %d", test.bandwidth, test.maximum, got, test.want)
		}
	}
}

func TestSaturatingRatio(t *testing.T) {
	if got := saturatingRatio(8_000_000, 3, 4); got != 6_000_000 {
		t.Fatalf("ordinary ratio = %d, want 6000000", got)
	}
	if got := saturatingRatio(^uint64(0), 4, 3); got != ^uint64(0) {
		t.Fatalf("overflowing ratio = %d, want uint64 max", got)
	}
}

func TestAutomaticVideoRateControlHonorsExplicitBitrate(t *testing.T) {
	// Rate control is stream-flavor agnostic: any controllable runtime gets
	// the controller (the Windows MFT and macOS VideoToolbox both accept
	// runtime bitrate updates, and it self-disables if an encoder refuses).
	runtime := &fakeCaptureRuntimeController{}
	explicit := &ScreenCapture{runtime: runtime, format: CaptureFormat{FPS: 30, BitrateKbps: 4000}}
	explicit.enableAutomaticVideoRateControl(CaptureConfig{FPS: 30, Bitrate: 4000})
	if explicit.rate == nil || !explicit.Format().Adaptive {
		t.Fatal("an explicit bitrate acts as the adaptation ceiling, so rate control must stay enabled")
	}

	automatic := &ScreenCapture{runtime: runtime, format: CaptureFormat{FPS: 30, BitrateKbps: 4000}}
	automatic.enableAutomaticVideoRateControl(CaptureConfig{FPS: 30})
	if automatic.rate == nil || !automatic.Format().Adaptive {
		t.Fatal("automatic linked capture did not enable rate control")
	}
}

func TestVideoRateControllerHonorsConfiguredFloor(t *testing.T) {
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "12000")
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()
	// A tiny bandwidth estimate under sustained congestion would normally
	// drive the bitrate to Apple's 1 Mbit/s floor; the configured floor must
	// keep text readable instead.
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
	})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(videoTelemetryInterval), CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
	})
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 12000 {
		t.Fatalf("floor bitrate = %d, want 12000", got)
	}

	// Invalid values fall back to Apple's floor rather than failing loudly.
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "not-a-number")
	if got := videoBitrateFloorKbps(); got != appleMinimumVideoBitrateKbps {
		t.Fatalf("fallback floor = %d, want %d", got, appleMinimumVideoBitrateKbps)
	}
}

func TestVideoRateControllerEmergencyTierBelowPreferredFloor(t *testing.T) {
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "12000")
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()

	// Ordinary congestion backs off to the preferred floor and stays there.
	for sample := 0; sample < 4; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At:                      now.Add(time.Duration(sample) * videoTelemetryInterval),
			CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
		})
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 12000 {
		t.Fatalf("preferred-floor bitrate = %d, want 12000", got)
	}

	// Congestion persisting past the emergency hold lets the controller
	// transition below the preferred floor, but never under 4 Mbit/s.
	for sample := 4; sample < 26; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At:                      now.Add(time.Duration(sample) * videoTelemetryInterval),
			CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
		})
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != videoEmergencyBitrateFloorKbps {
		t.Fatalf("emergency-tier bitrate = %d, want %d", got, videoEmergencyBitrateFloorKbps)
	}

	// Recovery ramps back toward the configured ceiling, one 25% step per
	// telemetry tick: 4000 -> 5000 -> 6250 across the two healthy samples.
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(26 * videoTelemetryInterval),
	})
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(26*videoTelemetryInterval + videoRecoveryHold),
	})
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 6250 {
		t.Fatalf("recovery bitrate = %d, want smooth step 6250", got)
	}
}

func TestVideoRateControllerKeepsFrameRateFixedByDefault(t *testing.T) {
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "12000")
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()
	// Sustained heavy congestion must adapt bitrate only: TVs hold a fixed
	// frame rate, so no 60->30 fps transition without DOUBLETAKE_DYNAMIC_FPS.
	for sample := 0; sample < 26; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At:                      now.Add(time.Duration(sample) * videoTelemetryInterval),
			CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
		})
	}
	if len(runtime.frames) != 0 {
		t.Fatalf("frame-rate changes without opt-in: %v", runtime.frames)
	}

	t.Setenv("DOUBLETAKE_DYNAMIC_FPS", "1")
	runtime.frames = nil
	controller = newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver = controller.attachReceiver()
	// Two congested observations set the fps candidate, the third one after
	// the 5s hysteresis steps one tier: 60 -> 30 fps (decoder-safe
	// capture-side thinning, no encoder reconfiguration).
	controller.observe(receiver, videoTransportMetrics{
		At: now, CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
	})
	controller.observe(receiver, videoTransportMetrics{
		At:                      now.Add(videoTelemetryInterval),
		CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
	})
	controller.observe(receiver, videoTransportMetrics{
		At:                      now.Add(videoFPSHysteresis + 2*videoTelemetryInterval),
		CongestionWindowRateBps: 500_000, WriteDuration: videoSlowWrite,
	})
	if !reflect.DeepEqual(runtime.frames, []int{30}) {
		t.Fatalf("opt-in frame-rate changes = %v, want [30]", runtime.frames)
	}
}

func TestVideoRateControllerActivityStaticSavesAndMotionRestores(t *testing.T) {
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "12000")
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()
	// Fair share at 35Mbps/60fps is ~72.9 KiB per frame: 5 KiB P-frames are
	// a static desktop (activity ~0.069), 60 KiB is heavy motion (~0.82).

	// The stepless curve starts descending immediately: one 25% step per
	// telemetry tick until the demand curve meets the preferred floor.
	for sample := 0; sample < 10; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), FrameBytes: 5000,
		})
	}
	if !reflect.DeepEqual(runtime.bitrates, []int{26_250, 19_688, 14_766, 12_000}) {
		t.Fatalf("static descent = %v, want smooth steps to the 12M floor", runtime.bitrates)
	}

	// After the 5s hold the idle tier engages and glides below the floor to
	// the 8M save target; capture-side thinning drops to 30fps.
	for sample := 10; sample <= 20; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), FrameBytes: 5000,
		})
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 8000 {
		t.Fatalf("idle saving bitrate = %d, want 8000", got)
	}
	if !reflect.DeepEqual(runtime.frames, []int{30}) {
		t.Fatalf("idle fps changes = %v, want [30]", runtime.frames)
	}

	// Heavy motion: the wake jumps straight to the demand target with a
	// keyframe (responsiveness outranks ramp smoothness for the first
	// interaction after stillness), and fps snaps back to 60.
	for sample := 21; sample <= 35; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), FrameBytes: 60_000,
		})
	}
	if !reflect.DeepEqual(runtime.frames, []int{30, 60}) {
		t.Fatalf("motion fps changes = %v, want [30 60]", runtime.frames)
	}
	if runtime.keys == 0 {
		t.Fatal("motion restore did not request a keyframe")
	}
	// Find the wake jump and bound-check only the steps after it.
	wake := -1
	for i := 1; i < len(runtime.bitrates); i++ {
		if runtime.bitrates[i] > runtime.bitrates[i-1] {
			wake = i
			break
		}
	}
	if wake < 1 || runtime.bitrates[wake] != 35_000 {
		t.Fatalf("wake bitrate = %v, want a single jump to the ceiling 35000", runtime.bitrates)
	}
	for i := wake + 1; i < len(runtime.bitrates); i++ {
		down, up := runtime.bitrates[i-1], runtime.bitrates[i]
		if up <= down {
			continue
		}
		if up > down+down/4+250 {
			t.Fatalf("recovery step %d -> %d exceeds one 25%% tick", down, up)
		}
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 35_000 {
		t.Fatalf("final bitrate = %d, want ceiling 35000", got)
	}
}

func TestVideoRateControllerActivityInstantWakeOnSingleFrame(t *testing.T) {
	t.Setenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS", "12000")
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()
	// Settle into the idle tier first: static descent, then 8M + 30fps.
	for sample := 0; sample <= 11; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), FrameBytes: 5000,
		})
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != 8000 {
		t.Fatalf("idle bitrate = %d, want 8000", got)
	}
	if !reflect.DeepEqual(runtime.frames, []int{30}) {
		t.Fatalf("idle fps changes = %v, want [30]", runtime.frames)
	}

	// One 12 KiB frame (instant activity 0.206) wakes the sender on the
	// spot: the gained EMA (0.146) is still under the low ratio, so only the
	// instant path may end the idle tier, jumping straight to the demand
	// target 8000 + 27000*0.206 and restoring 60fps with a keyframe.
	controller.observe(receiver, videoTransportMetrics{
		At: now.Add(12 * videoTelemetryInterval), FrameBytes: 12_000,
	})
	ratio := 12000.0 / 72916.67
	want := 8000 + int(float64(27000)*ratio*1.25)
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != want {
		t.Fatalf("instant-wake bitrate = %d, want demand target %d", got, want)
	}
	if !reflect.DeepEqual(runtime.frames, []int{30, 60}) {
		t.Fatalf("wake fps changes = %v, want [30 60]", runtime.frames)
	}
	if runtime.keys == 0 {
		t.Fatal("instant wake did not request a keyframe")
	}
}

func TestVideoRateControllerActivityKeyframesDoNotMasqueradeAsMotion(t *testing.T) {
	runtime := &fakeCaptureRuntimeController{}
	controller := newVideoRateController(runtime, 35_000, 60, func(videoRateState) {})
	receiver := controller.attachReceiver()
	now := time.Now()
	// Windows carry only non-keyframe bytes; a static screen with periodic
	// GOP refreshes must still settle into the 8M saving tier.
	for sample := 0; sample <= 24; sample++ {
		controller.observe(receiver, videoTransportMetrics{
			At: now.Add(time.Duration(sample) * videoTelemetryInterval), FrameBytes: 4000,
		})
	}
	if got := runtime.bitrates[len(runtime.bitrates)-1]; got != videoDefaultStaticKbps {
		t.Fatalf("static saving bitrate = %d, want %d", got, videoDefaultStaticKbps)
	}
}
