//go:build !darwin && !linux

package main

// Windows 等平台没有 getrusage；进程 CPU 时间留零值（前端显示 n/a）。
func selfRusage() (userSec, sysSec float64, maxrss int64) { return 0, 0, 0 }
