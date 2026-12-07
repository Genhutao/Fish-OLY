//go:build darwin || linux

package main

import "syscall"

// selfRusage 返回本进程累计用户态/内核态 CPU 秒数和 maxrss（darwin 字节，linux KB）。
func selfRusage() (userSec, sysSec float64, maxrss int64) {
	var ru syscall.Rusage
	_ = syscall.Getrusage(syscall.RUSAGE_SELF, &ru)
	return rusageSec(ru.Utime), rusageSec(ru.Stime), int64(ru.Maxrss)
}

func rusageSec(tv syscall.Timeval) float64 {
	return float64(tv.Sec) + float64(tv.Usec)/1e6
}
