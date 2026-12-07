package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSlugifyKeepsUnicode(t *testing.T) {
	cases := map[string]string{
		"张三":          "张三",
		"李 雷":         "李雷",
		"Alice":       "alice",
		"  Alice_01 ": "alice_01",
		"a/b\\c":      "abc", // 路径分隔符被丢弃，不能穿目录
		"....":        "",
		"':-":         "-",
	}
	for in, want := range cases {
		if got := slugify(in); got != want {
			t.Errorf("slugify(%q)=%q，期望 %q", in, got, want)
		}
	}
}

func TestSlugifyCapsAt32Runes(t *testing.T) {
	got := slugify(strings.Repeat("中", 40))
	if n := len([]rune(got)); n != 32 {
		t.Fatalf("截断后 %d 个字符，期望 32", n)
	}
}

func TestCreateUnicodeUserAndHas(t *testing.T) {
	dir := t.TempDir()
	reg := newUserRegistry(dir)
	if uid, err := reg.Create("张三"); err != nil || uid != "张三" {
		t.Fatalf("中文用户名创建失败: uid=%q err=%v", uid, err)
	}
	if !reg.Has("张三") {
		t.Fatal("Has 对刚创建的中文用户应返回 true")
	}
	st, err := os.Stat(filepath.Join(dir, "张三"))
	if err != nil || !st.IsDir() {
		t.Fatalf("中文用户目录没建出来: %v", err)
	}

	// 路径穿越 / 不存在的用户一律 false，普通 API 不会因此凭空播种。
	for _, bad := range []string{"..", "../x", "a/b", "/etc/passwd", "张三/..", ""} {
		if reg.Has(bad) {
			t.Errorf("Has(%q) 应为 false", bad)
		}
	}
	if uid, err := reg.Create("...."); err == nil {
		t.Fatalf("全非法字符应拒绝，却得到 uid=%q", uid)
	}
}

func TestHasRequiresExactDirectoryName(t *testing.T) {
	dir := t.TempDir()
	if err := os.MkdirAll(filepath.Join(dir, "Alice"), 0o755); err != nil {
		t.Fatal(err)
	}
	reg := newUserRegistry(dir)
	if !reg.Has("Alice") {
		t.Fatal("完全同名的目录应被识别")
	}
	// 大小写/归一化别名不能当成同一个用户：否则会开两个世界追加同一个日志。
	if reg.Has("alice") {
		t.Fatal("Has 对大小写别名应返回 false")
	}
	if reg.Has("ALICE") {
		t.Fatal("Has 对大小写别名应返回 false")
	}
}
