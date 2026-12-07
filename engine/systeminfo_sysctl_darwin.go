//go:build darwin

package main

import "syscall"

// sysctlString 读 macOS sysctl 字符串值；被剥掉的结尾 NUL 由调用方按需补零。
func sysctlString(name string) (string, error) {
	return syscall.Sysctl(name)
}
