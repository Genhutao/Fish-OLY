//go:build !darwin && !linux

package main

import "errors"

// Windows 等平台暂不采集磁盘容量；返回错误让 diskInfo 留零值（前端 n/a）。
func diskUsage(path string) (total, free, used uint64, err error) {
	return 0, 0, 0, errors.New("disk usage not implemented on this platform")
}
