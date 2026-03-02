package camera

// #cgo LDFLAGS: -lstrmiids -lole32 -loleaut32 -lquartz
// #include <dshow.h>
// #include "camera_windows.hpp"
import "C"

import (
	"fmt"
	"image"
	"io"
	"math"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unsafe"

	"github.com/pion/mediadevices/pkg/driver"
	"github.com/pion/mediadevices/pkg/driver/availability"
	"github.com/pion/mediadevices/pkg/frame"
	"github.com/pion/mediadevices/pkg/io/video"
	"github.com/pion/mediadevices/pkg/prop"
)

var (
	callbacks   = make(map[uintptr]*camera)
	callbacksMu sync.RWMutex

	dshowTraceFileOnce sync.Once
	dshowTraceFileMu   sync.Mutex
	dshowTraceFile     *os.File
)

type camera struct {
	name string

	// mu protects cam and lifecycle-owned fields during open/close transitions.
	mu  sync.Mutex
	cam *C.camera

	// closed is read from callback goroutines; atomic avoids lock contention.
	closed atomic.Bool

	// ch delivers decoded frame data from callback -> reader.
	ch chan []byte
	// done is closed on Close() to unblock a pending callback send.
	done chan struct{}

	buf       []byte
	frameSize int
	framePool sync.Pool

	callbackCount  atomic.Uint64
	enqueueCount   atomic.Uint64
	readCount      atomic.Uint64
	dropCount      atomic.Uint64
	staleDropCount atomic.Uint64
	queueDepth     atomic.Int64

	callbackInFlight atomic.Int64
	callbacksDrained chan struct{}
	drainOnce        sync.Once

	callbackLastAtNS atomic.Int64
	readLastAtNS     atomic.Int64
	lastEnqueueAtNS  atomic.Int64
	targetFPSMilli   atomic.Int64
	sourceFPSMilli   atomic.Int64
	readFPSMilli     atomic.Int64
}

func (c *camera) markCallbacksDrained() {
	c.drainOnce.Do(func() {
		if c.callbacksDrained != nil {
			close(c.callbacksDrained)
		}
	})
}

func (c *camera) registerCallback(cam *C.camera) {
	callbacksMu.Lock()
	callbacks[uintptr(unsafe.Pointer(cam))] = c
	callbacksMu.Unlock()
}

func (c *camera) unregisterCallbackAndWait(cam *C.camera) {
	if cam == nil {
		return
	}
	c.closed.Store(true)

	callbacksMu.Lock()
	delete(callbacks, uintptr(unsafe.Pointer(cam)))
	callbacksMu.Unlock()

	if c.callbackInFlight.Load() == 0 {
		c.markCallbacksDrained()
	}
	if c.callbacksDrained != nil {
		<-c.callbacksDrained
	}
}

func init() {
	Initialize()
}

func dshowTraceEnabled() bool {
	return os.Getenv("SHARKBITE_DSHOW_TRACE") == "1"
}

func dshowDefaultTraceFilePath() string {
	if p := os.Getenv("TEMP"); p != "" {
		return filepath.Join(p, "sharkbite-dshow-trace.log")
	}
	return filepath.Join(os.TempDir(), "sharkbite-dshow-trace.log")
}

func dshowTraceFilePath() string {
	if p := os.Getenv("SHARKBITE_DSHOW_TRACE_FILE"); p != "" {
		return p
	}
	return dshowDefaultTraceFilePath()
}

func dshowInitTraceFile() {
	path := dshowTraceFilePath()
	_ = os.Setenv("SHARKBITE_DSHOW_TRACE_FILE", path)

	f, err := os.OpenFile(path, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o644)
	if err != nil {
		return
	}
	dshowTraceFile = f
	_, _ = fmt.Fprintf(
		dshowTraceFile,
		"%s mediadevices/dshow: trace file %q\n",
		time.Now().Format(time.RFC3339Nano),
		path,
	)
}

func dshowTracef(format string, args ...interface{}) {
	if !dshowTraceEnabled() {
		return
	}

	dshowTraceFileOnce.Do(dshowInitTraceFile)
	if dshowTraceFile == nil {
		return
	}

	dshowTraceFileMu.Lock()
	defer dshowTraceFileMu.Unlock()
	_, _ = fmt.Fprintf(
		dshowTraceFile,
		"%s mediadevices/dshow: %s\n",
		time.Now().Format(time.RFC3339Nano),
		fmt.Sprintf(format, args...),
	)
}

func fpsMilliToString(fpsMilli int64) string {
	if fpsMilli <= 0 {
		return "0.00"
	}
	return fmt.Sprintf("%.2f", float64(fpsMilli)/1000.0)
}

func updateFPSMilliEstimate(lastAt, fpsMilli *atomic.Int64, nowNS int64) {
	prev := lastAt.Swap(nowNS)
	if prev == 0 || nowNS <= prev {
		return
	}
	deltaNS := nowNS - prev
	if deltaNS <= 0 {
		return
	}
	inst := (int64(time.Second) * 1000) / deltaNS
	if inst <= 0 || inst > 240_000 {
		return
	}
	old := fpsMilli.Load()
	if old == 0 {
		fpsMilli.Store(inst)
		return
	}
	// EMA: 7/8 historical + 1/8 new sample.
	fpsMilli.Store((old*7 + inst) / 8)
}

func fccString(fcc C.uint32_t) string {
	switch uint32(fcc) {
	case fourccNV12:
		return "NV12"
	case fourccYUY2:
		return "YUY2"
	default:
		return fmt.Sprintf("0x%08x", uint32(fcc))
	}
}

func isSoftwareCameraName(name string) bool {
	return strings.HasPrefix(strings.ToLower(name), "@device:sw:")
}

// Initialize finds and registers camera devices. This is part of an experimental API.
func Initialize() {
	C.CoInitializeEx(nil, C.COINIT_MULTITHREADED)

	var list C.cameraList
	var errStr *C.char
	if C.listCamera(&list, &errStr) != 0 {
		// Failed to list camera
		fmt.Printf("Failed to list camera: %s\n", C.GoString(errStr))
		return
	}

	for i := 0; i < int(list.num); i++ {
		label := C.GoString(C.getName(&list, C.int(i)))
		info := driver.Info{
			Label:      label,
			DeviceType: driver.Camera,
		}
		if fn := C.getFriendlyName(&list, C.int(i)); fn != nil {
			info.Name = C.GoString(fn)
		}
		driver.GetManager().Register(&camera{name: label}, info)
		dshowTracef("register camera[%d] label=%q friendly=%q", i, label, info.Name)
	}
	dshowTracef("initialize complete cameras=%d", int(list.num))

	C.freeCameraList(&list, &errStr)
}

// SetupObserver is a stub implementation for Windows.
func SetupObserver() error {
	return availability.ErrUnimplemented
}

// StartObserver is a stub implementation for Windows.
func StartObserver() error {
	return availability.ErrUnimplemented
}

// DestroyObserver is a stub implementation for Windows.
func DestroyObserver() error {
	return availability.ErrUnimplemented
}

func (c *camera) Open() error {
	// COM is per-thread on Windows. Go goroutines can run on any OS thread,
	// so ensure COM is initialized on the current one before making COM calls.
	C.CoInitializeEx(nil, C.COINIT_MULTITHREADED)

	c.mu.Lock()
	defer c.mu.Unlock()

	c.closed.Store(false)
	// Small buffer to prevent callback thread stalls if reader/encoder is
	// momentarily busy. Software/virtual cameras can burst at startup, so allow
	// a slightly deeper queue there.
	chCap := 2
	if isSoftwareCameraName(c.name) {
		// Software/virtual sources (e.g. OBS) tend to deliver frames in bursts.
		// A deeper queue smooths those bursts and reduces avoidable paced drops.
		chCap = 24
	}
	c.ch = make(chan []byte, chCap)
	c.done = make(chan struct{})
	c.callbackCount.Store(0)
	c.enqueueCount.Store(0)
	c.readCount.Store(0)
	c.dropCount.Store(0)
	c.staleDropCount.Store(0)
	c.queueDepth.Store(0)
	c.frameSize = 0
	c.framePool = sync.Pool{}
	c.callbackInFlight.Store(0)
	c.callbacksDrained = make(chan struct{})
	c.drainOnce = sync.Once{}
	c.callbackLastAtNS.Store(0)
	c.readLastAtNS.Store(0)
	c.lastEnqueueAtNS.Store(0)
	c.targetFPSMilli.Store(0)
	c.sourceFPSMilli.Store(0)
	c.readFPSMilli.Store(0)

	cam := (*C.camera)(C.calloc(1, C.size_t(C.sizeof_camera)))
	if cam == nil {
		return fmt.Errorf("failed to allocate camera state")
	}
	cam.name = C.CString(c.name)

	var errStr *C.char
	if C.listResolution(cam, &errStr) != 0 {
		C.free(unsafe.Pointer(cam.name))
		C.free(unsafe.Pointer(cam))
		return fmt.Errorf("failed to open device: %s", C.GoString(errStr))
	}
	c.cam = cam
	dshowTracef("open ok label=%q props=%d", c.name, int(cam.numProps))

	return nil
}

//export imageCallback
func imageCallback(cam uintptr) {
	callbacksMu.RLock()
	cb, ok := callbacks[uintptr(unsafe.Pointer(cam))]
	callbacksMu.RUnlock()
	if !ok {
		return
	}
	cb.callbackInFlight.Add(1)
	defer func() {
		if cb.callbackInFlight.Add(-1) == 0 && cb.closed.Load() {
			cb.markCallbacksDrained()
		}
	}()

	if cb.closed.Load() {
		cb.dropCount.Add(1)
		return
	}
	nowNS := time.Now().UnixNano()
	updateFPSMilliEstimate(&cb.callbackLastAtNS, &cb.sourceFPSMilli, nowNS)

	if targetFPS := cb.targetFPSMilli.Load(); targetFPS > 0 {
		sourceFPS := cb.sourceFPSMilli.Load()
		callbacksSeen := cb.callbackCount.Load()
		// Only enforce pre-copy target pacing when source is meaningfully above
		// target (about 5% margin). This avoids over-dropping when source ~=
		// target but callback timing is jittery/bursty.
		if callbacksSeen >= 30 && sourceFPS > (targetFPS+targetFPS/20) {
			minIntervalNS := (int64(time.Second) * 1000) / targetFPS
			last := cb.lastEnqueueAtNS.Load()
			if last != 0 && nowNS-last < minIntervalNS {
				drops := cb.dropCount.Add(1)
				if dshowTraceEnabled() && (drops <= 5 || drops%30 == 0) {
					dshowTracef(
						"drop targetfps label=%q drops=%d targetFps=%s srcFps=%s",
						cb.name,
						drops,
						fpsMilliToString(targetFPS),
						fpsMilliToString(sourceFPS),
					)
				}
				return
			}
		}
	}

	cb.mu.Lock()
	buf := cb.buf
	ch := cb.ch
	done := cb.done
	frameSize := cb.frameSize
	cb.mu.Unlock()

	if cb.closed.Load() || len(buf) == 0 || ch == nil || frameSize <= 0 {
		cb.dropCount.Add(1)
		return
	}

	var frame []byte
	if v := cb.framePool.Get(); v != nil {
		if pooled, ok := v.([]byte); ok && cap(pooled) >= frameSize {
			frame = pooled[:frameSize]
		}
	}
	if len(frame) != frameSize {
		frame = make([]byte, frameSize)
	}
	copy(frame, buf)
	n := cb.callbackCount.Add(1)
	if dshowTraceEnabled() && (n <= 20 || n%30 == 0) {
		dshowTracef("callback frame label=%q count=%d", cb.name, n)
	}

	// Adaptive pacing: when reader side is slower than callback cadence and a
	// backlog is forming, only enqueue at approximately the measured reader FPS.
	if chCap := cap(ch); chCap > 0 && !isSoftwareCameraName(cb.name) {
		backlog := cb.queueDepth.Load()
		if backlog < 0 {
			backlog = 0
		}
		// Start adaptive pacing only when queue pressure is high and sustained.
		if backlog >= int64((chCap*3)/4) {
			srcFPS := cb.sourceFPSMilli.Load()
			rdFPS := cb.readFPSMilli.Load()
			// Require a meaningful source>reader gap (~10%) to avoid oscillation
			// when rates are close and jittery.
			if srcFPS > 0 && rdFPS > 0 && rdFPS+rdFPS/10 < srcFPS {
				minIntervalNS := (int64(time.Second) * 1000) / rdFPS
				last := cb.lastEnqueueAtNS.Load()
				if last != 0 && nowNS-last < minIntervalNS {
					drops := cb.dropCount.Add(1)
					cb.framePool.Put(frame)
					if dshowTraceEnabled() && (drops <= 5 || drops%30 == 0) {
						dshowTracef(
							"drop paced label=%q drops=%d srcFps=%s readFps=%s backlog=%d chCap=%d",
							cb.name,
							drops,
							fpsMilliToString(srcFPS),
							fpsMilliToString(rdFPS),
							uint64(backlog),
							chCap,
						)
					}
					return
				}
			}
		}
	}

	select {
	case ch <- frame:
		cb.enqueueCount.Add(1)
		cb.queueDepth.Add(1)
		cb.lastEnqueueAtNS.Store(nowNS)
	case <-done:
		cb.dropCount.Add(1)
		cb.framePool.Put(frame)
	default:
		if isSoftwareCameraName(cb.name) {
			// Prefer newest frames for software/virtual cameras when queue is
			// saturated: evict one stale frame and enqueue latest.
			select {
			case old := <-ch:
				cb.framePool.Put(old)
				cb.staleDropCount.Add(1)
				cb.queueDepth.Add(-1)
				select {
				case ch <- frame:
					cb.enqueueCount.Add(1)
					cb.queueDepth.Add(1)
					cb.lastEnqueueAtNS.Store(nowNS)
					return
				default:
				}
			default:
			}
		}
		// Drop instead of blocking DirectShow callback thread.
		drops := cb.dropCount.Add(1)
		cb.framePool.Put(frame)
		if dshowTraceEnabled() && (drops <= 5 || drops%30 == 0) {
			enqueued := cb.enqueueCount.Load()
			reads := cb.readCount.Load()
			backlog := cb.queueDepth.Load()
			if backlog < 0 {
				backlog = 0
			}
			dshowTracef(
				"drop queuefull label=%q drops=%d callbacks=%d enqueued=%d reads=%d backlog=%d chCap=%d srcFps=%s readFps=%s",
				cb.name,
				drops,
				cb.callbackCount.Load(),
				enqueued,
				reads,
				uint64(backlog),
				cap(ch),
				fpsMilliToString(cb.sourceFPSMilli.Load()),
				fpsMilliToString(cb.readFPSMilli.Load()),
			)
		}
	}
}

func (c *camera) Close() error {
	c.closed.Store(true)

	c.mu.Lock()
	cam := c.cam
	ch := c.ch
	done := c.done
	c.ch = nil
	c.done = nil
	c.buf = nil
	c.mu.Unlock()

	c.unregisterCallbackAndWait(cam)

	if done != nil {
		close(done)
	}
	if cam != nil {
		C.freeCamera(cam)
		if cam.buf != 0 {
			C.free(unsafe.Pointer(uintptr(cam.buf)))
			cam.buf = 0
		}
		C.free(unsafe.Pointer(cam.name))
		C.free(unsafe.Pointer(cam))
		c.mu.Lock()
		if c.cam == cam {
			c.cam = nil
		}
		c.mu.Unlock()
	}
	if ch != nil {
		close(ch)
	}
	dshowTracef(
		"close label=%q callbacks=%d reads=%d drops=%d staleDrops=%d",
		c.name,
		c.callbackCount.Load(),
		c.readCount.Load(),
		c.dropCount.Load(),
		c.staleDropCount.Load(),
	)
	return nil
}

func (c *camera) VideoRecord(p prop.Media) (video.Reader, error) {
	C.CoInitializeEx(nil, C.COINIT_MULTITHREADED)

	c.mu.Lock()
	cam := c.cam
	c.mu.Unlock()
	if cam == nil {
		return nil, fmt.Errorf("failed to open device: camera is not initialized")
	}

	nPix := p.Width * p.Height
	bufSize := nPix * 2
	frameSize := nPix * 2
	if p.FrameFormat == frame.FormatNV12 {
		frameSize = nPix + nPix/2
		bufSize = frameSize
	}
	cBuf := C.malloc(C.size_t(bufSize))
	if cBuf == nil {
		return nil, fmt.Errorf("failed to allocate frame buffer")
	}
	c.mu.Lock()
	c.buf = unsafe.Slice((*byte)(cBuf), frameSize)
	c.frameSize = frameSize
	c.framePool = sync.Pool{}
	c.framePool.New = func() any {
		return make([]byte, frameSize)
	}
	c.mu.Unlock()
	cam.width = C.int(p.Width)
	cam.height = C.int(p.Height)
	fps := int(math.Round(float64(p.FrameRate)))
	if fps <= 0 {
		fps = 30
	}
	cam.fps = C.int(fps)
	c.targetFPSMilli.Store(int64(fps) * 1000)

	switch p.FrameFormat {
	case frame.FormatNV12:
		cam.fcc = fourccNV12
	default:
		cam.fcc = fourccYUY2
	}
	if cam.fcc == fourccNV12 && os.Getenv("SHARKBITE_DSHOW_FORCE_YUY2") == "1" &&
		strings.HasPrefix(strings.ToLower(c.name), "@device:sw:") &&
		cameraHasFormat(cam, C.int(p.Width), C.int(p.Height), C.uint32_t(fourccYUY2)) {
		cam.fcc = fourccYUY2
		dshowTracef(
			"videorecord force yuy2 label=%q req=%dx%d",
			c.name,
			p.Width,
			p.Height,
		)
	}
	dshowTracef(
		"videorecord begin label=%q req=%dx%d@%d format=%s targetFps=%s",
		c.name,
		p.Width,
		p.Height,
		fps,
		fccString(cam.fcc),
		fpsMilliToString(c.targetFPSMilli.Load()),
	)

	cam.buf = C.size_t(uintptr(cBuf))
	dshowTracef(
		"videorecord callback setup label=%q chCap=%d bufSize=%d fps=%d",
		c.name,
		cap(c.ch),
		bufSize,
		fps,
	)

	// Register callback target before starting DirectShow graph.
	// Some sources (notably virtual cameras) can emit a first sample during
	// Run(); if registration happens later, that sample is lost.
	c.registerCallback(cam)
	dshowTracef("videorecord callback registered label=%q key=%d", c.name, uintptr(unsafe.Pointer(cam)))

	var errStr *C.char
	if C.openCamera(cam, &errStr) != 0 {
		c.unregisterCallbackAndWait(cam)
		C.free(cBuf)
		c.mu.Lock()
		c.buf = nil
		c.mu.Unlock()
		cam.buf = 0
		return nil, fmt.Errorf("failed to open device: %s", C.GoString(errStr))
	}
	dshowTracef(
		"openCamera ok label=%q active=%dx%d format=%s",
		c.name,
		int(cam.width),
		int(cam.height),
		fccString(cam.fcc),
	)
	if dshowTraceEnabled() {
		go func(name string, cb *camera) {
			for _, sec := range []int{1, 3, 5} {
				time.Sleep(time.Duration(sec) * time.Second)
				dshowTracef(
					"startup watchdog label=%q t=%ds callbacks=%d reads=%d drops=%d closed=%t",
					name,
					sec,
					cb.callbackCount.Load(),
					cb.readCount.Load(),
					cb.dropCount.Load(),
					cb.closed.Load(),
				)
			}
		}(c.name, c)
	}

	lastProgress := time.Now()
	chCap := cap(c.ch)

	softwareCam := isSoftwareCameraName(c.name)

	r := video.ReaderFunc(func() (image.Image, func(), error) {
		b, ok := <-c.ch
		if !ok {
			dshowTracef("reader eof label=%q", c.name)
			return nil, func() {}, io.EOF
		}
		if q := c.queueDepth.Add(-1); q < 0 {
			c.queueDepth.Store(0)
		}

		if softwareCam {
			for {
				select {
				case newer, ok := <-c.ch:
					if !ok {
						break
					}
					c.framePool.Put(b)
					c.staleDropCount.Add(1)
					b = newer
					if q := c.queueDepth.Add(-1); q < 0 {
						c.queueDepth.Store(0)
					}
				default:
					goto drained
				}
			}
		}

	drained:
		releaseBuf := func() {
			c.framePool.Put(b)
		}
		nowNS := time.Now().UnixNano()
		updateFPSMilliEstimate(&c.readLastAtNS, &c.readFPSMilli, nowNS)
		reads := c.readCount.Add(1)
		if dshowTraceEnabled() && (reads <= 20 || time.Since(lastProgress) >= 1*time.Second) {
			callbacks := c.callbackCount.Load()
			enqueued := c.enqueueCount.Load()
			drops := c.dropCount.Load()
			backlog := c.queueDepth.Load()
			if backlog < 0 {
				backlog = 0
			}
			dshowTracef(
				"reader frame label=%q reads=%d callbacks=%d enqueued=%d drops=%d staleDrops=%d backlog=%d chCap=%d srcFps=%s readFps=%s bytes=%d",
				c.name,
				reads,
				callbacks,
				enqueued,
				drops,
				c.staleDropCount.Load(),
				uint64(backlog),
				chCap,
				fpsMilliToString(c.sourceFPSMilli.Load()),
				fpsMilliToString(c.readFPSMilli.Load()),
				len(b),
			)
			lastProgress = time.Now()
		}

		if p.FrameFormat == frame.FormatNV12 {
			// I420: Y plane (nPix) + U plane (nPix/4) + V plane (nPix/4)
			img := &image.YCbCr{}
			img.Y = b[:nPix]
			img.Cb = b[nPix : nPix+nPix/4]
			img.Cr = b[nPix+nPix/4 : nPix+nPix/2]
			img.YStride = p.Width
			img.CStride = p.Width / 2
			img.SubsampleRatio = image.YCbCrSubsampleRatio420
			img.Rect = image.Rect(0, 0, p.Width, p.Height)
			return img, releaseBuf, nil
		} else { // YUY2
			// I422: Y plane (nPix) + Cb plane (nPix/2) + Cr plane (nPix/2)
			img := &image.YCbCr{}
			img.Y = b[:nPix]
			img.Cb = b[nPix : nPix+nPix/2]
			img.Cr = b[nPix+nPix/2 : nPix*2]
			img.YStride = p.Width
			img.CStride = p.Width / 2
			img.SubsampleRatio = image.YCbCrSubsampleRatio422
			img.Rect = image.Rect(0, 0, p.Width, p.Height)
			return img, releaseBuf, nil
		}
	})
	return r, nil
}

func cameraHasFormat(cam *C.camera, w, h C.int, fcc C.uint32_t) bool {
	if cam == nil {
		return false
	}
	for i := C.int(0); i < cam.numProps; i++ {
		p := C.getProp(cam, i)
		if p == nil {
			continue
		}
		if p.width == w && p.height == h && p.fcc == fcc {
			return true
		}
	}
	return false
}

func (c *camera) Properties() []prop.Media {
	c.mu.Lock()
	cam := c.cam
	c.mu.Unlock()
	if cam == nil {
		return nil
	}

	properties := []prop.Media{}
	for i := 0; i < int(cam.numProps); i++ {
		p := C.getProp(cam, C.int(i))
		w := int(p.width)
		h := int(p.height)
		if w <= 0 || h <= 0 {
			continue
		}
		var fmt frame.Format
		switch p.fcc {
		case fourccYUY2:
			fmt = frame.FormatYUY2
		case fourccNV12:
			fmt = frame.FormatNV12
		default:
			continue
		}
		properties = append(properties, prop.Media{
			Video: prop.Video{
				Width:       w,
				Height:      h,
				FrameFormat: fmt,
			},
		})
		dshowTracef("property label=%q idx=%d %dx%d format=%v", c.name, i, w, h, fmt)
	}
	dshowTracef("properties done label=%q count=%d", c.name, len(properties))
	return properties
}

const (
	fourccYUY2 = 0x32595559
	fourccNV12 = 0x3231564E
)
