//go:build !darwin

package main

import "errors"

// 非 macOS 平台没有 sysctl；调用方会回退到 /proc 或留零值。
func sysctlString(name string) (string, error) {
	return "", errors.New("sysctl not available on this platform")
}
