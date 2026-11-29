package memory

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"testing"
	"unsafe"
)

// ── 归属方案对比基准 ──────────────────────────────────────────────────────
// feat-engine（user/role 双标签）与 feat-memory-uuid（角色 UUID 直配）两个分支
// 共用同一套负载，bench 名与负载参数必须保持一致，否则数字不可比。
// 负载：N 条互不重复的合成记忆（文本带索引 token，保证各成独立槽），
// 检索查询从同一语料取句。占用量化：结构体尺寸 + 槽/快照 JSON 字节数。

const (
	benchSlots = 1000 // Search / 占用 基准的槽数
	benchWrite = 500  // Write 重复写基准的循环语料条数
)

var benchTopics = []string{"工作", "家庭", "健康", "饮食", "旅行", "阅读", "音乐", "运动"}

// benchTexts 生成 n 条互不相似的文本（带索引 token，向量必不相同 → 各自成槽）。
func benchTexts(n int) []string {
	out := make([]string, n)
	for i := 0; i < n; i++ {
		t := benchTopics[i%len(benchTopics)]
		out[i] = fmt.Sprintf("用户%d月%d日提到%s相关的事情第%d件，细节记录在案", 1+i%12, 1+i%28, t, i)
	}
	return out
}

// benchSeed 用负载文本建满一个库（每次调用新库，避免互相污染）。
// 走 ApplyWrite 直接建槽：不做相似度归并，n 条必得 n 个槽，且建库成本 O(n)；
// 写路径的真实成本由 BenchmarkWriteDupScan 单独量。
func benchSeed(tb testing.TB, n int) *Store {
	tb.Helper()
	st := NewStore()
	sc := Scope{User: "bench-user", Role: "bench-role"}
	for i, text := range benchTexts(n) {
		st.ApplyWrite(sc, fmt.Sprintf("slot-%d", i), fmt.Sprintf("mem-%d", i),
			Layers[i%len(Layers)], text, 1+i%30, 3, 1, nil)
	}
	return st
}

// BenchmarkSearchMatch 归属匹配 + 相似度打分的全路径成本（库内所有槽都过 user/role 门）。
func BenchmarkSearchMatch(b *testing.B) {
	st := benchSeed(b, benchSlots)
	sc := Scope{User: "bench-user", Role: "bench-role"}
	texts := benchTexts(benchSlots)
	// 预热：ApplyWrite 建库后槽向量是懒算的，先跑一次把全库向量算好缓存，
	// 否则 b.N=1 的冷启动会把向量计算混进检索成本。
	st.Search(texts[0], sc, 3, 40)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		st.Search(texts[i%len(texts)], sc, 3, 40)
	}
}

// BenchmarkSearchMismatch 归属不匹配：只量过滤门的成本（全部槽被拦，不打分不排序）。
func BenchmarkSearchMismatch(b *testing.B) {
	st := benchSeed(b, benchSlots)
	sc := Scope{User: "nobody-else", Role: "nobody-role"}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		st.Search("完全无关的一句查询", sc, 3, 40)
	}
}

// BenchmarkWriteDupScan 写重复文本：每次都要扫全库找归并目标（dup 判定路径）。
func BenchmarkWriteDupScan(b *testing.B) {
	st := benchSeed(b, benchWrite)
	sc := Scope{User: "bench-user", Role: "bench-role"}
	texts := benchTexts(benchWrite)
	// 预热：同上，先把全库槽向量算好，扫描成本才是稳态的。
	st.WriteDetailed(sc, "F", texts[0], 40, 3, nil)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		st.WriteDetailed(sc, "F", texts[i%benchWrite], 40, 3, nil)
	}
}

// TestFootprintReport 占用量化：结构体尺寸 + 序列化字节数。跑法：
// go test -run TestFootprintReport -v ./memory/
func TestFootprintReport(t *testing.T) {
	st := benchSeed(t, benchSlots)
	t.Logf("sizeof Member=%dB Slot=%dB Hit=%dB",
		unsafe.Sizeof(Member{}), unsafe.Sizeof(Slot{}), unsafe.Sizeof(Hit{}))

	svs := st.Slots()
	total := 0
	for _, sv := range svs {
		bs, _ := json.Marshal(sv)
		total += len(bs)
	}
	t.Logf("槽JSON: %d 个 共%dB 均值%dB/槽", len(svs), total, total/len(svs))

	mbs, _ := json.Marshal(svs[0].Members[0])
	t.Logf("单成员JSON=%dB", len(mbs))

	path := filepath.Join(t.TempDir(), "snap.json")
	if err := st.Save(path); err != nil {
		t.Fatal(err)
	}
	fi, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("快照(%d槽)=%dB 均值%.1fB/槽", len(svs), fi.Size(), float64(fi.Size())/float64(len(svs)))
}
