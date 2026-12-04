package main

// systeminfo.go — 服务端资源采集，纯标准库。
//
// 进程侧（runtime + getrusage）全平台精确。宿主侧 Linux 读 /proc；
// 新版 macOS 把 kern.cp_time / vm.page_active_count 这类内核计数器藏掉了、
// stdlib 的 Sysctl 对整型/结构体键只回原始字节，所以 darwin 退一步用
// 少量 CLI 采样（vm_stat / ps / sysctl -n，2 秒缓存），够看板用。
// 采集不到的字段留零值，前端把 0 的数值展示成 n/a。

import (
	"encoding/binary"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

// ── 进程 ─────────────────────────────────────────────────────────────────

type ProcInfo struct {
	PID         int     `json:"pid"`
	UptimeSec   float64 `json:"uptimeSec"`
	GoVersion   string  `json:"goVersion"`
	Goroutines  int     `json:"goroutines"`
	GOMAXPROCS  int     `json:"gomaxprocs"`
	HeapAlloc   uint64  `json:"heapAlloc"` // 活对象字节
	SysBytes    uint64  `json:"sysBytes"`  // 向 OS 要的总字节
	HeapObjects uint64  `json:"heapObjects"`
	NumGC       uint32  `json:"numGC"`
	GCPauseMs   float64 `json:"gcPauseMs"`
	CPUUserSec  float64 `json:"cpuUserSec"` // 累计用户态 CPU 秒
	CPUSysSec   float64 `json:"cpuSysSec"`  // 累计内核态 CPU 秒
	RSSBytes    uint64  `json:"rssBytes"`
}

var procStart = time.Now()

func procInfo() ProcInfo {
	var ms runtime.MemStats
	runtime.ReadMemStats(&ms)
	ru := syscall.Rusage{}
	_ = syscall.Getrusage(syscall.RUSAGE_SELF, &ru)
	return ProcInfo{
		PID: os.Getpid(), UptimeSec: time.Since(procStart).Seconds(),
		GoVersion: runtime.Version(), Goroutines: runtime.NumGoroutine(),
		GOMAXPROCS: runtime.GOMAXPROCS(0),
		HeapAlloc:  ms.HeapAlloc, SysBytes: ms.Sys, HeapObjects: ms.HeapObjects,
		NumGC: ms.NumGC, GCPauseMs: float64(ms.PauseTotalNs) / 1e6,
		CPUUserSec: rusageSec(ru.Utime), CPUSysSec: rusageSec(ru.Stime),
		RSSBytes: maxrssBytes(ru.Maxrss),
	}
}

func rusageSec(tv syscall.Timeval) float64 {
	return float64(tv.Sec) + float64(tv.Usec)/1e6
}

// maxrss：darwin 报字节，linux 报 KB。
func maxrssBytes(v int64) uint64 {
	if runtime.GOOS == "darwin" {
		return uint64(v)
	}
	return uint64(v) * 1024
}

// ── 宿主 ─────────────────────────────────────────────────────────────────

type HostInfo struct {
	Hostname  string  `json:"hostname"`
	OS        string  `json:"os"`
	Arch      string  `json:"arch"`
	NumCPU    int     `json:"numCPU"`
	UptimeSec float64 `json:"uptimeSec"`

	Load1  float64 `json:"load1"`
	Load5  float64 `json:"load5"`
	Load15 float64 `json:"load15"`

	CPUPercent float64 `json:"cpuPercent"` // 全机繁忙度 0-100
	CPUUser    float64 `json:"cpuUser"`
	CPUSys     float64 `json:"cpuSys"`
	CPUIdle    float64 `json:"cpuIdle"`

	MemTotal  uint64 `json:"memTotal"`
	MemUsed   uint64 `json:"memUsed"`   // 活内存（darwin=active+wired+压缩器）
	MemCached uint64 `json:"memCached"` // 可回收缓存（linux=available-free）
	MemFree   uint64 `json:"memFree"`
	SwapTotal uint64 `json:"swapTotal"`
	SwapUsed  uint64 `json:"swapUsed"`
}

func hostInfo() HostInfo {
	h := HostInfo{
		Hostname: hostName(), OS: runtime.GOOS, Arch: runtime.GOARCH,
		NumCPU: runtime.NumCPU(), UptimeSec: bootUptime(),
	}
	if runtime.GOOS == "darwin" {
		if d := darwinSample(); d.ok {
			h.Load1, h.Load5, h.Load15 = d.load1, d.load5, d.load15
			h.CPUPercent, h.CPUUser, h.CPUSys, h.CPUIdle = d.cpuBusy, d.cpuUser, d.cpuSys, d.cpuIdle
			h.MemTotal, h.MemUsed, h.MemCached, h.MemFree = d.memTotal, d.memUsed, d.memCached, d.memFree
			h.SwapTotal, h.SwapUsed = d.swapTotal, d.swapUsed
		}
		return h
	}
	h.Load1, h.Load5, h.Load15 = loadAvg()
	h.CPUPercent, h.CPUUser, h.CPUSys, h.CPUIdle = cpuPercent()
	h.MemTotal, h.MemUsed, h.MemCached, h.MemFree = memUsage()
	h.SwapTotal, h.SwapUsed = swapUsage()
	return h
}

func hostName() string {
	if n, err := os.Hostname(); err == nil {
		return n
	}
	return ""
}

// le64 从原始 sysctl 字节里解小端 u64（stdlib Sysctl 会剥掉结尾一个 NUL，
// 不足的位按 0 补）。hw.memsize / kern.boottime / vm.page_* 这类键用。
func le64(b []byte, off int) uint64 {
	var v [8]byte
	for i := 0; i < 8 && off+i < len(b); i++ {
		v[i] = b[off+i]
	}
	return binary.LittleEndian.Uint64(v[:])
}

func bootUptime() float64 {
	if runtime.GOOS == "darwin" {
		if s, err := syscall.Sysctl("kern.boottime"); err == nil {
			if sec := le64([]byte(s), 0); sec > 0 {
				return time.Since(time.Unix(int64(sec), 0)).Seconds()
			}
		}
		return 0
	}
	if raw, err := os.ReadFile("/proc/uptime"); err == nil {
		f := strings.Fields(string(raw))
		if len(f) > 0 {
			v, _ := strconv.ParseFloat(f[0], 64)
			return v
		}
	}
	return 0
}

func loadAvg() (l1, l5, l15 float64) {
	if raw, err := os.ReadFile("/proc/loadavg"); err == nil {
		f := strings.Fields(string(raw))
		if len(f) >= 3 {
			l1, _ = strconv.ParseFloat(f[0], 64)
			l5, _ = strconv.ParseFloat(f[1], 64)
			l15, _ = strconv.ParseFloat(f[2], 64)
		}
	}
	return
}

// ── CPU 差分（linux） ─────────────────────────────────────────────────────

// readCPUTicks 读出 [user, nice, sys, idle]。
func readCPUTicks() ([4]float64, bool) {
	var out [4]float64
	raw, err := os.ReadFile("/proc/stat")
	if err != nil {
		return out, false
	}
	for _, line := range strings.Split(string(raw), "\n") {
		if !strings.HasPrefix(line, "cpu ") {
			continue
		}
		f := strings.Fields(line)[1:]
		for i := 0; i < 4 && i < len(f); i++ {
			out[i], _ = strconv.ParseFloat(f[i], 64)
		}
		return out, true
	}
	return out, false
}

var (
	cpuMu      sync.Mutex
	cpuLastAt  time.Time
	cpuLastRaw [4]float64
	cpuLastPct [4]float64 // busy user sys idle
)

func cpuPercent() (busy, user, sys, idle float64) {
	now := time.Now()
	raw, ok := readCPUTicks()
	if !ok {
		return
	}
	cpuMu.Lock()
	defer cpuMu.Unlock()
	if !cpuLastAt.IsZero() && now.Sub(cpuLastAt) < 500*time.Millisecond {
		return cpuLastPct[0], cpuLastPct[1], cpuLastPct[2], cpuLastPct[3]
	}
	if !cpuLastAt.IsZero() {
		d := [4]float64{}
		total := 0.0
		for i := range raw {
			d[i] = raw[i] - cpuLastRaw[i]
			if d[i] < 0 {
				d[i] = 0
			}
			total += d[i]
		}
		if total > 0 {
			pct := [4]float64{}
			for i := range d {
				pct[i] = d[i] / total * 100
			}
			busy = pct[0] + pct[1] + pct[2]
			user, sys, idle = pct[0]+pct[1], pct[2], pct[3]
			cpuLastPct = [4]float64{busy, user, sys, idle}
		}
	}
	cpuLastAt, cpuLastRaw = now, raw
	return
}

// ── 内存（linux） ────────────────────────────────────────────────────────

func memUsage() (total, used, cached, free uint64) {
	raw, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return
	}
	get := func(key string) uint64 {
		for _, line := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(line, key+":") {
				v, _ := strconv.ParseUint(strings.Fields(line[1+len(key):])[0], 10, 64)
				return v * 1024
			}
		}
		return 0
	}
	total = get("MemTotal")
	avail := get("MemAvailable")
	free = get("MemFree")
	if total >= avail {
		used = total - avail
	}
	if avail > free {
		cached = avail - free
	}
	return
}

func swapUsage() (total, used uint64) {
	raw, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return
	}
	get := func(key string) uint64 {
		for _, line := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(line, key+":") {
				v, _ := strconv.ParseUint(strings.Fields(line[1+len(key):])[0], 10, 64)
				return v * 1024
			}
		}
		return 0
	}
	total, free := get("SwapTotal"), get("SwapFree")
	if total >= free {
		used = total - free
	}
	return
}

// ── darwin 采样（CLI 汇总，2 秒缓存） ─────────────────────────────────────

type darwinData struct {
	ok        bool
	load1     float64
	load5     float64
	load15    float64
	cpuBusy   float64
	cpuUser   float64
	cpuSys    float64
	cpuIdle   float64
	memTotal  uint64
	memUsed   uint64 // active + wired + 压缩器占的
	memCached uint64 // inactive + speculative + purgeable
	memFree   uint64 // 真空页
	swapTotal uint64
	swapUsed  uint64
}

var (
	darwinMu   sync.Mutex
	darwinAt   time.Time
	darwinLast darwinData
	vmStatRe   = regexp.MustCompile(`Pages\s+(free|active|inactive|speculative|wired down|purgeable|occupied by compressor):?\s+(\d+)`)
	numRe      = regexp.MustCompile(`(\d+\.?\d*)`)
	swapKV     = regexp.MustCompile(`([\d.]+)([KMG])`)
)

func darwinSample() darwinData {
	darwinMu.Lock()
	defer darwinMu.Unlock()
	if !darwinAt.IsZero() && time.Since(darwinAt) < 2*time.Second {
		return darwinLast
	}
	d := darwinData{}
	d.ok = true
	d.memTotal = le64(syctlBytes("hw.memsize"), 0)

	// CPU：ps 的 %cpu 是逐进程的近期使用率，总和 ≈ 全机繁忙（近似值）。
	if out, err := exec.Command("ps", "-Ao", "%cpu=").Output(); err == nil {
		sum := 0.0
		for _, line := range strings.Split(string(out), "\n") {
			line = strings.TrimSpace(line)
			if line == "" {
				continue
			}
			if v, err := strconv.ParseFloat(line, 64); err == nil {
				sum += v
			}
		}
		if ncpu := float64(runtime.NumCPU()); ncpu > 0 {
			d.cpuBusy = sum / ncpu
			if d.cpuBusy > 100 {
				d.cpuBusy = 100
			}
		}
	}

	// 负载：sysctl -n vm.loadavg 输出 "{ 5.72 6.75 5.49 }"。
	if out, err := exec.Command("sysctl", "-n", "vm.loadavg").Output(); err == nil {
		f := numRe.FindAllStringSubmatch(string(out), -1)
		if len(f) >= 3 {
			d.load1, _ = strconv.ParseFloat(f[0][1], 64)
			d.load5, _ = strconv.ParseFloat(f[1][1], 64)
			d.load15, _ = strconv.ParseFloat(f[2][1], 64)
		}
	}

	// 内存：vm_stat 的页计数 × 页大小。
	ps := le64(syctlBytes("vm.pagesize"), 0)
	if ps == 0 {
		ps = 16384
	}
	if out, err := exec.Command("vm_stat").Output(); err == nil {
		pages := map[string]float64{}
		for _, m := range vmStatRe.FindAllStringSubmatch(string(out), -1) {
			pages[m[1]], _ = strconv.ParseFloat(m[2], 64)
		}
		u := func(keys ...string) uint64 {
			n := 0.0
			for _, k := range keys {
				n += pages[k]
			}
			return uint64(n * float64(ps))
		}
		d.memFree = u("free")
		d.memUsed = u("active", "wired down", "occupied by compressor")
		d.memCached = u("inactive", "speculative", "purgeable")
	}

	// swap：sysctl -n vm.swapusage 是格式化字符串。
	if out, err := exec.Command("sysctl", "-n", "vm.swapusage").Output(); err == nil {
		s := string(out)
		unit := func(u string) uint64 {
			switch u {
			case "G":
				return 1 << 30
			case "M":
				return 1 << 20
			case "K":
				return 1 << 10
			}
			return 1
		}
		if m := swapKV.FindStringSubmatch(s); m != nil {
			v, _ := strconv.ParseFloat(m[1], 64)
			d.swapTotal = uint64(v * float64(unit(m[2])))
		}
		if m := swapKV.FindStringSubmatch(strings.SplitN(s, "used =", 2)[1]); m != nil {
			v, _ := strconv.ParseFloat(m[1], 64)
			d.swapUsed = uint64(v * float64(unit(m[2])))
		}
	}
	darwinAt, darwinLast = time.Now(), d
	return d
}

// syctlBytes 读 sysctl 原始字节（stdlib 只回 string；结尾被剥的 NUL 由 le64 补零）。
func syctlBytes(name string) []byte {
	s, err := syscall.Sysctl(name)
	if err != nil {
		return nil
	}
	return []byte(s)
}

// ── 磁盘与数据目录 ────────────────────────────────────────────────────────

type DiskInfo struct {
	Path       string  `json:"path"`
	TotalBytes uint64  `json:"totalBytes"`
	FreeBytes  uint64  `json:"freeBytes"`
	UsedBytes  uint64  `json:"usedBytes"`
	UsedPct    float64 `json:"usedPct"`
}

func diskInfo(path string) DiskInfo {
	out := DiskInfo{Path: path}
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return out
	}
	bs := uint64(st.Bsize)
	out.TotalBytes = st.Blocks * bs
	out.FreeBytes = st.Bavail * bs
	out.UsedBytes = (st.Blocks - st.Bfree) * bs
	if out.TotalBytes > 0 {
		out.UsedPct = float64(out.UsedBytes) / float64(out.TotalBytes) * 100
	}
	return out
}

// dirBytes 递归统计目录占用（数据目录规模不大，直接走）。
func dirBytes(root string) uint64 {
	var n uint64
	_ = filepath.Walk(root, func(p string, info os.FileInfo, err error) error {
		if err == nil && !info.IsDir() {
			n += uint64(info.Size())
		}
		return nil
	})
	return n
}
