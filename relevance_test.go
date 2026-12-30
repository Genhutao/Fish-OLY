package main

import "testing"

func TestRelevance(t *testing.T) {
	for _, tc := range []struct{ query, desired, other string }{
		{"月亮", "昨晚，月亮升上海面", "这是一声巨响"},
		{"古风音乐", "古风与古典音乐", "只是风"},
		{"quiet gardens", "quiet paths through gardens", "some quotations"},
		{"STAR", "a star beside the lake", "nearby"},
	} {
		q := analyze(tc.query)
		if q.match(tc.desired, nil) <= q.match(tc.other, nil) {
			t.Errorf("query %q failed", tc.query)
		}
	}
	if analyze("回家").match("完全无关", []string{"回家"}) != 1 {
		t.Error("tag match lost")
	}
	if analyze("").match("123", nil) != 0 {
		t.Error("empty query matched")
	}
}
func BenchmarkRecall(b *testing.B) {
	a := NewApp()
	for i := range 2000 {
		a.addMemoryLocked("seed-2", "月色下的森林，有一条石板路通向村庄，庭院里曾有两盏灯。", float64(i%10)/10, nil)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		a.RecallMemories("seed-2", "庭院里的月光", 5)
	}
}
