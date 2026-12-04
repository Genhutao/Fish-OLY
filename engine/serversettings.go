package main

// ── server 设置（data/server.json）─────────────────────────────────────────
//
// 与模型配置 data/settings.json（runtime.NewClient 读）是两回事：这里存的是
// 引擎自身的运行参数——后台时间自动刷新、备份节奏、每日事件上限。
// 管理台「设置」页经 /api/admin/settings 读写；改完即时生效（atomic 应用进
// 调度器，备份循环每 30s 读一次），不重启。

import (
	"encoding/json"
	"fmt"
	"os"
	"sync"
	"time"

	"oly/engine/world"
)

// AutoRefreshSettings 后台时间自动刷新：世界时间与现实对齐（1 tick = 1 分钟），
// 每 IntervalSec 秒推进一次；MaxTicks 限单次推进的拍数（0=不限），等效限速。
type AutoRefreshSettings struct {
	Enabled     bool `json:"enabled"`
	IntervalSec int  `json:"intervalSec"`
	MaxTicks    int  `json:"maxTicks"`
}

// BackupSettings 备份节奏：每 Hours 小时一轮、保留最近 Keep 轮。
// 每次备份先把暂存记忆提交进 VSA，再快照——备份点即记忆回滚点。
type BackupSettings struct {
	Enabled bool `json:"enabled"`
	Hours   int  `json:"hours"`
	Keep    int  `json:"keep"`
}

type ServerSettings struct {
	AutoRefresh   AutoRefreshSettings `json:"autoRefresh"`
	Backup        BackupSettings      `json:"backup"`
	DailyEventCap int                 `json:"dailyEventCap"` // 每日事件（模型调用）上限，当日实际值按种子取 [1/4 上限, 上限]
}

func defaultServerSettings(autoTick bool) ServerSettings {
	return ServerSettings{
		AutoRefresh: AutoRefreshSettings{Enabled: autoTick, IntervalSec: 10, MaxTicks: 0},
		Backup:      BackupSettings{Enabled: true, Hours: 6, Keep: 7},
		// 40 = 旧 dailyBudget 常量，行为不变
		DailyEventCap: 40,
	}
}

// normalize 校验并规范化：超范围直接报错（管理台 toast 显示，不静默钳制）。
func (s *ServerSettings) normalize() error {
	if s.AutoRefresh.IntervalSec < 1 || s.AutoRefresh.IntervalSec > 86400 {
		return fmt.Errorf("刷新间隔需在 1–86400 秒之间")
	}
	if s.AutoRefresh.MaxTicks < 0 || s.AutoRefresh.MaxTicks > 100000 {
		return fmt.Errorf("单次推进上限需在 0–100000 之间（0=不限）")
	}
	if s.Backup.Hours < 1 || s.Backup.Hours > 720 {
		return fmt.Errorf("备份间隔需在 1–720 小时之间")
	}
	if s.Backup.Keep < 1 || s.Backup.Keep > 100 {
		return fmt.Errorf("备份保留轮数需在 1–100 之间")
	}
	if s.DailyEventCap < 1 || s.DailyEventCap > 1000 {
		return fmt.Errorf("每日事件上限需在 1–1000 之间")
	}
	return nil
}

// apply 把设置推进调度器（atomic 读，运行中的世界立刻按新参数走）。
func (s *ServerSettings) apply(sc *world.Scheduler) {
	sc.SetAutoRefresh(s.AutoRefresh.Enabled,
		time.Duration(s.AutoRefresh.IntervalSec)*time.Second, s.AutoRefresh.MaxTicks)
	sc.SetDailyEventCap(s.DailyEventCap)
}

// settingsStore 是 server.json 的内存句柄，读写都过锁。
type settingsStore struct {
	mu   sync.RWMutex
	path string
	st   ServerSettings
}

// loadServerSettings 读 server.json；缺失或损坏就用默认值兜底并重新落盘。
// 文件里缺的字段保持默认值（向前兼容新增字段）。
func loadServerSettings(path string, autoTick bool) *settingsStore {
	st := defaultServerSettings(autoTick)
	if raw, err := os.ReadFile(path); err == nil {
		_ = json.Unmarshal(raw, &st)
	}
	s := &settingsStore{path: path, st: st}
	if err := s.save(); err != nil {
		fmt.Printf("server 设置落盘失败: %v\n", err)
	}
	return s
}

// save 原子写盘（tmp + rename）。
func (s *settingsStore) save() error {
	raw, err := json.MarshalIndent(s.st, "", "  ")
	if err != nil {
		return err
	}
	tmp := s.path + ".tmp"
	if err := os.WriteFile(tmp, raw, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, s.path)
}

func (s *settingsStore) Get() ServerSettings {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.st
}

// Update 校验 + 落盘 + 返回规范化后的设置。
func (s *settingsStore) Update(next ServerSettings) (ServerSettings, error) {
	if err := next.normalize(); err != nil {
		return s.Get(), err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.st = next
	if err := s.save(); err != nil {
		return s.st, err
	}
	return s.st, nil
}

// apply 把当前设置推进调度器。
func (s *settingsStore) apply(sc *world.Scheduler) {
	st := s.Get()
	st.apply(sc)
}
