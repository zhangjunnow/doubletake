package airplay

import (
	"log"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	// Apple's screen sender assigns 75 percent of the current network bandwidth
	// estimate to video, then clamps that budget to a 1--40 Mbit/s range. Keep
	// doubletake's resolution-derived bitrate as the upper bound: it is both a
	// quality setting and a guard against needlessly saturating a local network.
	videoBandwidthAllocationNumerator   = 3
	videoBandwidthAllocationDenominator = 4
	appleMinimumVideoBitrateKbps        = 1000

	videoTelemetryInterval = 500 * time.Millisecond
	videoTelemetryMaxAge   = 2 * time.Second
	videoRecoveryHold      = 2 * time.Second
	videoFPSHysteresis     = 5 * time.Second
	videoSlowWrite         = 25 * time.Millisecond
	videoSlowWriteSamples  = 2
	videoQueueDelayLimit   = 10 * time.Millisecond
	videoQueueDelaySamples = 3

	// Sustained-congestion emergency tier. The preferred floor (usually
	// DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS) keeps presentations readable; only
	// after congestion persists this long may the controller transition below
	// it, so a hopelessly saturated link degrades to a still-live picture
	// instead of stalling.
	videoDeepBackoffHold           = 10 * time.Second
	videoEmergencyBitrateFloorKbps = 4000

	// Content-activity curve (Apple-style, stepless). Encoded access-unit
	// sizes are the motion proxy: a static desktop emits tiny P-frames while
	// a scroll or video playback runs near the encoder's fair per-frame
	// share. Measured on encoded bytes, so it needs no pixel access and works
	// on any encoder. The bitrate target follows a continuous demand curve
	// (idle floor + share of the ceiling proportional to motion) instead of
	// discrete tiers; an EMA plus the per-tick step clamp keep every
	// transition a smooth ramp.
	videoActivityLowRatio   = 0.15
	videoActivityStaticHold = 5 * time.Second
	videoActivityMaxAge     = 3 * time.Second
	videoDefaultStaticKbps  = 8000
	// Real video playback saturates 80-90% of the encoder's fair share
	// rather than the full share (the encoder spends only what the content
	// needs). The demand gain keeps such content at the configured ceiling,
	// while the encoder-fill feedback still anchors mid-curve targets.
	videoActivityDemandGain = 1.25
	// A single fresh frame at this activity ends the idle tier immediately,
	// so the first mouse move or keystroke after stillness wakes the sender
	// on the spot instead of waiting for the EMA to accumulate (idle-noise
	// frames score ~0.09; cursor and keystroke frames score 0.2-0.5).
	videoInstantWakeRatio = 0.20
)

// videoTransportMetrics is deliberately independent of Linux's tcp_info.
// Other operating systems can populate the same observations from their own
// socket APIs without changing capture or rate-control policy.
type videoTransportMetrics struct {
	At                      time.Time
	DeliveryRateBps         uint64
	PacingRateBps           uint64
	CongestionWindowRateBps uint64
	BytesAcked              uint64
	BytesRetransmitted      uint64
	NotSentBytes            uint32
	RoundTripTime           time.Duration
	RoundTripVariation      time.Duration
	MinimumRoundTripTime    time.Duration
	WriteDuration           time.Duration
	// FrameBytes is the sender's average encoded payload per non-keyframe
	// over the sampling window (0 = no frames in the window). It feeds the
	// content-activity tiers; the congestion signals above stay independent.
	FrameBytes       int
	transportSampled bool
}

func (sample videoTransportMetrics) hasTransportSample() bool {
	// Tests and future platform samplers may construct useful partial metrics.
	// The explicit bit distinguishes a valid all-zero kernel sample from the
	// portable write-only observation used when socket telemetry is unavailable.
	return sample.transportSampled || sample.DeliveryRateBps != 0 || sample.PacingRateBps != 0 ||
		sample.CongestionWindowRateBps != 0 || sample.BytesAcked != 0 ||
		sample.BytesRetransmitted != 0 || sample.NotSentBytes != 0 ||
		sample.RoundTripTime != 0 || sample.MinimumRoundTripTime != 0
}

type videoReceiverRateState struct {
	lastSeen           time.Time
	availableBps       uint64
	bytesAcked         uint64
	bytesRetransmitted uint64
	notSentBytes       uint32
	queuePressure      int
	slowWrites         int
	minimumRTT         time.Duration
	queueDelay         time.Duration
	delayPressure      int
	hasCounters        bool
	congested          bool
}

type videoRateController struct {
	mu sync.Mutex

	runtime captureRuntimeController
	publish func(videoRateState)

	maxBitrateKbps int
	minBitrateKbps int
	maxFPS         int
	bitrateKbps    int
	fps            int

	receivers map[uint64]*videoReceiverRateState
	nextID    uint64

	lastBitrateChange time.Time
	congestedSince    time.Time
	fpsCandidate      int
	fpsCandidateSince time.Time

	// Content-activity state (Apple-style stepless demand curve).
	staticBitrateKbps  int
	activityFrameBytes int
	activityAt         time.Time
	activityEMA        float64
	activityEMAValid   bool
	staticSince        time.Time
	activitySaving     bool

	// fpsDynamic opts into congestion-driven frame-rate thinning
	// (DOUBLETAKE_DYNAMIC_FPS). TVs hold a fixed frame rate; congestion
	// adapts bitrate only unless opted in. Content-activity frame-rate
	// changes (static 60->30) run separately and stay decoder-safe: they
	// drop captured frames and never reconfigure the encoder.
	fpsDynamic bool

	bitrateControlFailed bool

	// locked freezes all encoder-side adaptation (bitrate and frame rate)
	// for receiver-compatibility debugging (DOUBLETAKE_LOCK_BITRATE).
	locked           bool
	fpsControlFailed bool
}

type videoRateState struct {
	bitrateKbps            int
	fps                    int
	estimatedBandwidthKbps int
	receivers              int
}

func newVideoRateController(runtime captureRuntimeController, bitrateKbps, fps int, publish func(videoRateState)) *videoRateController {
	if runtime == nil || bitrateKbps <= 0 || fps <= 0 {
		return nil
	}
	minimum := videoBitrateFloorKbps()
	c := &videoRateController{
		runtime:           runtime,
		publish:           publish,
		maxBitrateKbps:    bitrateKbps,
		minBitrateKbps:    minimum,
		maxFPS:            fps,
		bitrateKbps:       bitrateKbps,
		fps:               fps,
		receivers:         make(map[uint64]*videoReceiverRateState),
		locked:            os.Getenv("DOUBLETAKE_LOCK_BITRATE") != "",
		fpsDynamic:        os.Getenv("DOUBLETAKE_DYNAMIC_FPS") != "",
		staticBitrateKbps: videoStaticTierKbps(bitrateKbps),
	}
	if minimum > appleMinimumVideoBitrateKbps {
		log.Printf("[CAPTURE] video bitrate floor: %d kbps (DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS)", minimum)
	}
	log.Printf("[CAPTURE] content-activity curve: %d..%d kbps follows motion demand steplessly; idle %d kbps+30fps after %v of stillness",
		c.staticBitrateKbps, c.maxBitrateKbps, c.staticBitrateKbps, videoActivityStaticHold)
	c.publishLocked(0)
	return c
}

// videoStaticTierKbps picks the static-screen saving bitrate
// (DOUBLETAKE_STATIC_BITRATE_KBPS, default 8 Mbit/s), clamped between the
// emergency floor and the session ceiling.
func videoStaticTierKbps(maxBitrateKbps int) int {
	value := videoDefaultStaticKbps
	if raw := strings.TrimSpace(os.Getenv("DOUBLETAKE_STATIC_BITRATE_KBPS")); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed <= 0 {
			log.Printf("[CAPTURE] ignoring invalid DOUBLETAKE_STATIC_BITRATE_KBPS %q", raw)
		} else {
			value = parsed
		}
	}
	if value < videoEmergencyBitrateFloorKbps {
		value = videoEmergencyBitrateFloorKbps
	}
	if value > maxBitrateKbps {
		value = maxBitrateKbps
	}
	return value
}

// videoBitrateFloorKbps returns the lowest bitrate the rate controller may
// pick. Apple's own floor is 1 Mbit/s, which renders text unreadable; deployments
// that prefer a readable picture under congestion can raise it, e.g.
// DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS=12000 keeps a presentation legible while
// still adapting between the floor and the configured ceiling.
func videoBitrateFloorKbps() int {
	raw := strings.TrimSpace(os.Getenv("DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS"))
	if raw == "" {
		return appleMinimumVideoBitrateKbps
	}
	value, err := strconv.Atoi(raw)
	if err != nil || value <= 0 {
		log.Printf("[CAPTURE] ignoring invalid DOUBLETAKE_MIN_VIDEO_BITRATE_KBPS %q", raw)
		return appleMinimumVideoBitrateKbps
	}
	return value
}

func (c *videoRateController) attachReceiver() uint64 {
	if c == nil {
		return 0
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	c.nextID++
	c.receivers[c.nextID] = &videoReceiverRateState{}
	c.publishLocked(c.weakestBandwidthLocked(time.Now()))
	return c.nextID
}

func (c *videoRateController) detachReceiver(id uint64) {
	if c == nil || id == 0 {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	delete(c.receivers, id)
	c.recalculateLocked(time.Now())
}

func (c *videoRateController) observe(id uint64, sample videoTransportMetrics) {
	if c == nil || id == 0 {
		return
	}
	if sample.At.IsZero() {
		sample.At = time.Now()
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	receiver := c.receivers[id]
	if receiver == nil {
		return
	}
	receiver.lastSeen = sample.At
	var reason string
	receiver.congested, reason = c.sampleIsCongestedLocked(receiver, sample)
	estimate := c.estimateAvailableBandwidthLocked(sample)
	if estimate != 0 {
		receiver.availableBps = estimate
	} else if receiver.congested && receiver.availableBps == 0 {
		// Slow writes remain useful on platforms without a socket bandwidth API.
		// Seed an estimate whose 75-percent allocation equals the current rate;
		// the congestion backoff below will then lower it once.
		receiver.availableBps = saturatingRatio(
			uint64(c.bitrateKbps*1000),
			videoBandwidthAllocationDenominator,
			videoBandwidthAllocationNumerator,
		)
	}
	dbg("[RATE] receiver=%d available=%d kbps delivery=%d kbps pacing=%d kbps cwnd=%d kbps rtt=%v rttvar=%v queue-delay=%v notsent=%d write=%v congested=%t reason=%s",
		id, receiver.availableBps/1000, sample.DeliveryRateBps/1000, sample.PacingRateBps/1000,
		sample.CongestionWindowRateBps/1000, sample.RoundTripTime, sample.RoundTripVariation, receiver.queueDelay,
		sample.NotSentBytes, sample.WriteDuration, receiver.congested, reason)
	if sample.hasTransportSample() {
		receiver.bytesAcked = sample.BytesAcked
		receiver.bytesRetransmitted = sample.BytesRetransmitted
		receiver.notSentBytes = sample.NotSentBytes
		receiver.hasCounters = true
	}
	if sample.FrameBytes > 0 {
		c.activityFrameBytes = sample.FrameBytes
		c.activityAt = sample.At
		fairFrameBytes := float64(c.maxBitrateKbps) * 1000 / 8 / float64(c.maxFPS)
		activity := float64(sample.FrameBytes) / fairFrameBytes
		if activity > 1 {
			activity = 1
		}
		if c.activityEMAValid {
			c.activityEMA += (activity - c.activityEMA) * 0.5
		} else {
			c.activityEMA = activity
			c.activityEMAValid = true
		}
	}
	c.recalculateLocked(sample.At)
}

func (c *videoRateController) estimateAvailableBandwidthLocked(sample videoTransportMetrics) uint64 {
	// TCP delivery rate is commonly application-limited for a screen stream.
	// Restore the same 4/3 headroom that Apple's later 3/4 allocation removes,
	// otherwise every observation would recursively lower its own offered load.
	delivery := sample.DeliveryRateBps
	if delivery != 0 {
		delivery = saturatingRatio(delivery, videoBandwidthAllocationDenominator, videoBandwidthAllocationNumerator)
	}
	capacity := sample.CongestionWindowRateBps
	if sample.PacingRateBps != 0 && (capacity == 0 || sample.PacingRateBps < capacity) {
		capacity = sample.PacingRateBps
	}
	if delivery == 0 {
		return capacity
	}
	// Kernel congestion-window and pacing estimates can be extremely large on
	// a quiet LAN. Permit useful recovery headroom but never let them claim more
	// than twice the recently delivered rate.
	deliveryCeiling := saturatingMultiply(delivery, 2)
	if capacity > deliveryCeiling {
		capacity = deliveryCeiling
	}
	if capacity > delivery {
		return capacity
	}
	return delivery
}

func (c *videoRateController) sampleIsCongestedLocked(receiver *videoReceiverRateState, sample videoTransportMetrics) (bool, string) {
	// A single slow write is ordinary Wi-Fi jitter (54-115 ms stalls appeared
	// on a quiet network while the bandwidth estimate stayed healthy). Only
	// consecutive slow writes indicate sustained backpressure. A missing
	// write observation (zero duration) counts as healthy, matching the
	// original single-sample behavior for platforms without write timing.
	if sample.WriteDuration >= videoSlowWrite {
		receiver.slowWrites++
	} else {
		receiver.slowWrites = 0
	}
	if receiver.slowWrites >= videoSlowWriteSamples {
		return true, "slow-write"
	}
	if !sample.hasTransportSample() {
		return false, "none"
	}
	// Apple's rate controller records one-way relative delay so it can react to
	// queue growth before packets are lost. TCP_INFO does not expose receiver
	// OWRD, but RTT growth above the connection minimum is the same receiver-
	// neutral signal with the reverse-path component folded in. Require three
	// consecutive observations above ten milliseconds to ignore an isolated
	// wireless or scheduler spike.
	receiver.queueDelay = 0
	if sample.RoundTripTime > 0 {
		minimumRTT := sample.MinimumRoundTripTime
		if minimumRTT <= 0 {
			minimumRTT = sample.RoundTripTime
		}
		if receiver.minimumRTT == 0 || minimumRTT < receiver.minimumRTT {
			receiver.minimumRTT = minimumRTT
		}
		if sample.RoundTripTime > receiver.minimumRTT {
			receiver.queueDelay = sample.RoundTripTime - receiver.minimumRTT
		}
		if receiver.queueDelay > videoQueueDelayLimit {
			receiver.delayPressure++
		} else {
			receiver.delayPressure = 0
		}
		if receiver.delayPressure >= videoQueueDelaySamples {
			return true, "queue-delay"
		}
	} else {
		receiver.delayPressure = 0
	}
	if receiver.hasCounters && sample.BytesRetransmitted > receiver.bytesRetransmitted {
		retransmitted := sample.BytesRetransmitted - receiver.bytesRetransmitted
		acknowledged := uint64(0)
		if sample.BytesAcked > receiver.bytesAcked {
			acknowledged = sample.BytesAcked - receiver.bytesAcked
		}
		// One retransmitted segment on an otherwise healthy TCP path is noise.
		// Treat retransmission as congestion only when at least 4 KiB and roughly
		// five percent of newly acknowledged data had to be sent again.
		threshold := acknowledged / 20
		if threshold < 4<<10 {
			threshold = 4 << 10
		}
		if retransmitted >= threshold {
			return true, "retransmission"
		}
	}
	// A small send buffer is normally occupied by a few frames. Require a queue
	// materially larger than that buffer, which is nondecreasing for three
	// observations, before treating it as persistent pressure.
	fps := c.fps
	if fps <= 0 {
		fps = 30
	}
	queuedLimit := uint64(c.bitrateKbps*1000/8/fps) * 6
	if queuedLimit < 128<<10 {
		queuedLimit = 128 << 10
	}
	if uint64(sample.NotSentBytes) >= queuedLimit && sample.NotSentBytes >= receiver.notSentBytes {
		receiver.queuePressure++
	} else {
		receiver.queuePressure = 0
	}
	if receiver.queuePressure >= 3 {
		return true, "send-queue"
	}
	return false, "none"
}

func (c *videoRateController) recalculateLocked(now time.Time) {
	available := c.weakestBandwidthLocked(now)
	congested := c.anyCongestedLocked(now)
	minimum := c.minBitrateKbps
	if minimum <= 0 {
		minimum = appleMinimumVideoBitrateKbps
	}
	if c.maxBitrateKbps < minimum {
		minimum = c.maxBitrateKbps
	}

	// Track how long congestion has persisted. The preferred floor holds
	// during ordinary backoff; only sustained congestion (a link that is
	// genuinely too slow, not a momentary jitter) unlocks the emergency tier
	// below it, and recovery always climbs straight back to the ceiling.
	if congested {
		if c.congestedSince.IsZero() {
			c.congestedSince = now
		}
	} else {
		c.congestedSince = time.Time{}
	}
	hardFloor := minimum
	if congested && now.Sub(c.congestedSince) >= videoDeepBackoffHold &&
		videoEmergencyBitrateFloorKbps < hardFloor {
		hardFloor = videoEmergencyBitrateFloorKbps
	}
	if c.maxBitrateKbps < hardFloor {
		hardFloor = c.maxBitrateKbps
	}

	// Content-activity evaluation (Apple-style stepless demand curve scored
	// on the encoded per-frame byte EMA): the bitrate target follows motion
	// demand continuously — video playback pulls it to the ceiling, page
	// turns and cursor moves land proportionally in between, and stillness
	// glides toward the floor. The 5s static dwell gates only the extra idle
	// save (8 Mbit/s + 30fps); the per-tick step clamp turns every target
	// change into a smooth ramp, so there are no tier hops to feel.
	wasSaving := c.activitySaving
	targetKbps, idle := c.activityTargetLocked(now)
	instant := c.instantActivityLocked(now)
	// Instant wake: while saving, one fresh frame at real motion scale ends
	// the idle tier on the spot (the EMA needs a few ticks to catch up, and
	// interaction must not).
	if c.activitySaving && instant >= videoInstantWakeRatio {
		c.staticSince = time.Time{}
		idle = false
	}
	// Fast path / slow path coordination: the EMA carries sustained demand,
	// the freshest frame carries instantaneous demand. The target never
	// falls below what the newest frame still demands, so a wake jump holds
	// steady until the EMA catches up instead of oscillating down and
	// climbing back, and a motion burst lifts the target without waiting
	// for the average.
	if !idle {
		if instantTarget := c.staticBitrateKbps + int(float64(c.maxBitrateKbps-c.staticBitrateKbps)*instant); instantTarget > targetKbps {
			targetKbps = instantTarget
		}
	}
	if idle && !wasSaving {
		log.Printf("[CAPTURE] content idle: %d kbps + 30fps saving tier", c.staticBitrateKbps)
	}
	if !idle && wasSaving {
		log.Printf("[CAPTURE] content active: ramping back toward ceiling %d kbps + %dfps", c.maxBitrateKbps, c.maxFPS)
	}
	c.activitySaving = idle

	// Hold the configured ceiling unless a real congestion signal appears.
	// The bandwidth estimate is application-limited for a screen stream: it
	// mirrors whatever the encoder is currently sending, so honoring it on a
	// healthy network would ratchet quality down without end (observed as an
	// 8.3 -> 2.5 Mbit/s decay). Only backpressure, retransmission, queue
	// growth, queue delay, or a static screen justify backing off.
	desired := targetKbps
	if congested {
		if available > 0 {
			allocatedKbps := saturatingRatio(available, videoBandwidthAllocationNumerator, videoBandwidthAllocationDenominator) / 1000
			if allocatedKbps < uint64(desired) {
				desired = int(allocatedKbps)
			}
		}
		backoff := c.bitrateKbps * 3 / 4
		if backoff < minimum {
			backoff = minimum
		}
		if desired > backoff {
			desired = backoff
		}
	}
	// The preferred floor protects active content; the idle tier is allowed
	// below it (never under the emergency floor).
	if idle && hardFloor > c.staticBitrateKbps {
		hardFloor = c.staticBitrateKbps
	}
	if desired < hardFloor {
		desired = hardFloor
	}
	if desired > c.maxBitrateKbps {
		desired = c.maxBitrateKbps
	}

	// Smooth stepping for content-driven changes: at most one 25% step per
	// telemetry tick, so idle ramps and tier transitions never jump. Congestion
	// drops skip the ramp and apply instantly — protecting a saturated link
	// outranks smoothness (congestion already fades naturally, since each
	// backoff event clamps to 75% of the previous rate).
	step := c.bitrateKbps / 4
	if step < 250 {
		step = 250
	}
	switch {
	case desired < c.bitrateKbps:
		if congested {
			c.applyBitrateLocked(desired, now)
			break
		}
		next := c.bitrateKbps - step
		if next < desired {
			next = desired
		}
		c.applyBitrateLocked(next, now)
	case desired > c.bitrateKbps:
		if wasSaving && !idle {
			// Waking from the idle tier is content demand, not an estimate:
			// jump straight to the target and request a keyframe so the
			// picture is sharp from its first frame. Responsiveness outranks
			// ramp smoothness for the first interaction after stillness.
			if err := c.runtime.requestKeyFrame(); err != nil {
				log.Printf("[CAPTURE] keyframe request after content activity failed: %v", err)
			}
			c.applyBitrateLocked(desired, now)
			break
		}
		if now.Sub(c.lastBitrateChange) < videoTelemetryInterval {
			break
		}
		next := c.bitrateKbps + step
		if next > desired {
			next = desired
		}
		c.applyBitrateLocked(next, now)
	}

	// Frame-rate ownership is exclusive, never concurrent: while congested
	// the (opt-in) congestion controller owns the frame rate, because link
	// protection outranks content preference; otherwise the content
	// controller owns it (idle 30fps, active back to the maximum). The two
	// never fight over the same encoder call.
	if congested && available > 0 {
		c.updateFPSLocked(appleVideoFrameRate(available, c.maxFPS), now)
	} else {
		c.updateActivityFPSLocked(idle, now)
	}
	c.publishLocked(available)
}

// activityTargetLocked maps the per-frame byte EMA onto a continuous bitrate
// target between the idle saving bitrate and the session ceiling. Motion
// demand and encoder supply meet on the curve: the encoder only spends what
// the content needs, so a static desktop settles near the floor while
// scrolling and video pull the target toward the ceiling. Once the EMA stays
// under the low ratio for the static dwell, the screen counts as idle.
func (c *videoRateController) activityTargetLocked(now time.Time) (int, bool) {
	if c.activityFrameBytes > 0 && c.activityEMAValid && now.Sub(c.activityAt) <= videoActivityMaxAge {
		score := c.activityEMA * videoActivityDemandGain
		if score > 1 {
			score = 1
		}
		if score >= videoActivityLowRatio {
			c.staticSince = time.Time{}
		} else if c.staticSince.IsZero() {
			c.staticSince = now
		}
		if !c.staticSince.IsZero() && now.Sub(c.staticSince) >= videoActivityStaticHold {
			return c.staticBitrateKbps, true
		}
		target := c.staticBitrateKbps + int(float64(c.maxBitrateKbps-c.staticBitrateKbps)*score)
		return target, false
	}
	return c.maxBitrateKbps, false
}

// instantActivityLocked scores the freshest encoded frame against the
// encoder's fair share with the demand gain applied. Unlike the EMA it
// reflects this very frame, which is what instant wake keys on.
func (c *videoRateController) instantActivityLocked(now time.Time) float64 {
	if c.activityFrameBytes <= 0 || !c.activityEMAValid || now.Sub(c.activityAt) > videoActivityMaxAge {
		return 0
	}
	fairFrameBytes := float64(c.maxBitrateKbps) * 1000 / 8 / float64(c.maxFPS)
	score := float64(c.activityFrameBytes) / fairFrameBytes * videoActivityDemandGain
	if score > 1 {
		score = 1
	}
	return score
}

func (c *videoRateController) updateActivityFPSLocked(idle bool, now time.Time) {
	if c.fpsControlFailed || c.locked {
		return
	}
	want := c.maxFPS
	if idle && c.maxFPS > 30 {
		want = 30
	}
	if want == c.fps {
		return
	}
	next := adjacentVideoFrameRate(c.fps, want, c.maxFPS)
	if err := c.runtime.setFrameRate(next); err != nil {
		c.fpsControlFailed = true
		log.Printf("[CAPTURE] disabling automatic video frame-rate changes for this pipeline: %v", err)
		return
	}
	log.Printf("[CAPTURE] content controller changed video frame rate from %d to %d fps", c.fps, next)
	c.fps = next
}

func (c *videoRateController) weakestBandwidthLocked(now time.Time) uint64 {
	var weakest uint64
	for _, receiver := range c.receivers {
		if receiver.availableBps == 0 || receiver.lastSeen.IsZero() || now.Sub(receiver.lastSeen) > videoTelemetryMaxAge {
			continue
		}
		if weakest == 0 || receiver.availableBps < weakest {
			weakest = receiver.availableBps
		}
	}
	return weakest
}

func (c *videoRateController) anyCongestedLocked(now time.Time) bool {
	for _, receiver := range c.receivers {
		if receiver.congested && !receiver.lastSeen.IsZero() && now.Sub(receiver.lastSeen) <= videoTelemetryMaxAge {
			return true
		}
	}
	return false
}

func (c *videoRateController) applyBitrateLocked(bitrate int, now time.Time) {
	if c.bitrateControlFailed || bitrate == c.bitrateKbps {
		return
	}
	if err := c.runtime.setBitrateKbps(bitrate); err != nil {
		c.bitrateControlFailed = true
		log.Printf("[CAPTURE] disabling automatic video bitrate changes for this encoder: %v", err)
		return
	}
	log.Printf("[CAPTURE] network controller changed video bitrate from %d to %d kbps", c.bitrateKbps, bitrate)
	c.bitrateKbps = bitrate
	c.lastBitrateChange = now
}

func appleVideoFrameRate(availableBps uint64, maximum int) int {
	fps := 60
	switch {
	case availableBps < 500_000:
		fps = 10
	case availableBps < 1_000_000:
		fps = 20
	case availableBps < 4_000_000:
		fps = 30
	}
	if fps > maximum {
		fps = maximum
	}
	return fps
}

func (c *videoRateController) updateFPSLocked(target int, now time.Time) {
	// Frame rate stays fixed unless explicitly opted in (DOUBLETAKE_DYNAMIC_FPS):
	// TVs hold a constant frame rate, and bitrate adaptation alone already
	// carries the congestion response. The thinning path itself is decoder-
	// safe (capture-side frame dropping, no encoder/SPS reconfiguration).
	if !c.fpsDynamic || c.fpsControlFailed || c.locked || target <= 0 || target == c.fps {
		c.resetFPSCandidateLocked()
		return
	}
	if target != c.fpsCandidate {
		c.fpsCandidate = target
		c.fpsCandidateSince = now
		return
	}
	if now.Sub(c.fpsCandidateSince) < videoFPSHysteresis {
		return
	}
	next := adjacentVideoFrameRate(c.fps, target, c.maxFPS)
	if err := c.runtime.setFrameRate(next); err != nil {
		c.fpsControlFailed = true
		log.Printf("[CAPTURE] disabling automatic video frame-rate changes for this pipeline: %v", err)
		return
	}
	log.Printf("[CAPTURE] network controller changed video frame rate from %d to %d fps", c.fps, next)
	c.fps = next
	c.fpsCandidateSince = now
}

func adjacentVideoFrameRate(current, target, maximum int) int {
	levels := []int{10, 20, 30, 60}
	if target > maximum {
		target = maximum
	}
	if target < current {
		for i := len(levels) - 1; i >= 0; i-- {
			if levels[i] < current {
				if levels[i] < target {
					return target
				}
				return levels[i]
			}
		}
		return target
	}
	for _, level := range levels {
		if level > current {
			if level > target || level > maximum {
				return target
			}
			return level
		}
	}
	return target
}

func (c *videoRateController) resetFPSCandidateLocked() {
	c.fpsCandidate = 0
	c.fpsCandidateSince = time.Time{}
}

func (c *videoRateController) publishLocked(availableBps uint64) {
	if c.publish == nil {
		return
	}
	c.publish(videoRateState{
		bitrateKbps:            c.bitrateKbps,
		fps:                    c.fps,
		estimatedBandwidthKbps: int(availableBps / 1000),
		receivers:              len(c.receivers),
	})
}

func saturatingRatio(value, numerator, denominator uint64) uint64 {
	if denominator == 0 {
		return ^uint64(0)
	}
	quotient, remainder := value/denominator, value%denominator
	whole := saturatingMultiply(quotient, numerator)
	if whole == ^uint64(0) {
		return whole
	}
	if remainder != 0 && numerator > ^uint64(0)/remainder {
		return ^uint64(0)
	}
	fraction := remainder * numerator / denominator
	if fraction > ^uint64(0)-whole {
		return ^uint64(0)
	}
	return whole + fraction
}

func saturatingMultiply(a, b uint64) uint64 {
	if a != 0 && b > ^uint64(0)/a {
		return ^uint64(0)
	}
	return a * b
}
