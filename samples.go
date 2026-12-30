package main

import "strings"

// Small, authored examples for installations without an upstream. Always
// returned with ChatMessage.Mock. Never repeat the last line in a scene.
type sampleScene struct {
	words            []string
	moon, sun, other string
}

var sampleScenes = []sampleScene{
	{[]string{"晚安", "好梦", "睡觉", "good night"},
		"「灯留着吧。」她把烛芯拨短了些，「等你睡着，我再吹熄。」",
		"「晚安！这颗小星星会替你数羊。它只能数到七，后面就得靠你自己啦。」",
		"「晚安。剩下的故事，明天从这一页继续。」"},
	{[]string{"累了", "难过", "不开心", "孤独", "烦恼", "伤心"},
		"千鹤将热茶推到你手边。「不必急着开口。我今晚有空。」",
		"艾尔熄掉了绕着头顶飞的小灯。「我在听呢。想先聊一聊，还是去走一圈？」",
		"「我在这里。今天哪件事让你最难过？」"},
	{[]string{"雪", "下雨", "雨夜", "淋雨"},
		"「披风带好。西廊的石阶很滑。」千鹤举起灯，往你这边挪了半步。",
		"「等一下，试试我新学的暖风咒！」一缕微风钻进袖口，带着烤栗子的香气。",
		"「屋檐下还能站两个人。要在这里等天气放晴吗？」"},
	{[]string{"琴", "曲子", "音乐", "弹一", "听歌"},
		"千鹤收起剑，指尖轻轻按住琴弦。「你想听山中的风，还是江上的夜雨？」",
		"「我来打拍子！」艾尔伸手一挥，窗边的光点排成了一串会跳舞的小音符。",
		"「我喜欢听人练习时停下来又重来的那几小节。你平时听什么？」"},
	{[]string{"魔法", "学院", "咒语", "上课"},
		"「学院门前那盏会自己走路的灯，是谁做的？」千鹤别过目光，「只是好奇。」",
		"「想看我的第一件作品吗？」艾尔吹了声口哨，门口的小灯跌跌撞撞地跑了过来。",
		"「如果能把一件小事交给魔法来做，你会选什么？」"},
	{[]string{"月", "庭院", "星星", "星空", "夜色"},
		"「抬头。云散了。」千鹤侧身让出半边石凳，衣袖下露出一枚刻着鹤羽的铜铃。",
		"「别动，月光落在你肩上了。」艾尔用指尖拈起一小团银光，笑着递给你。",
		"「去院子里看看吧。等眼睛习惯了夜色，还能看到更多星星。」"},
	{[]string{"你好", "早安", "早上好", "初次见面", "hello", "嗨"},
		"「苍月千鹤。」她微微颔首，收起了横在膝上的琴。「你呢，该怎么称呼？」",
		"「嗨，我是艾尔！」他赶忙给你腾出一张椅子，「赶巧，我刚烤好一盘奶油面包。」",
		"「你好。我们从哪件事开始聊？」"},
	{[]string{"出发", "一起", "去哪", "走吧", "旅行"},
		"「跟紧我。」千鹤走出几步，又停下等你。「走山路，还是沿河去？」",
		"「那就出发！我带了地图和点心。」艾尔把地图转了半圈，「等会儿，北边在哪？」",
		"「要不沿着这条路走到尽头，看看转角后面有什么？」"},
}

func sampleReply(persona *Persona, text string, prior []ChatMessage) string {
	if persona == nil {
		return "「我在听。接下来呢？」"
	}
	last := ""
	for i := len(prior) - 1; i >= 0; i-- {
		if prior[i].Role == "assistant" && prior[i].PersonaID == persona.ID {
			last = prior[i].Content
			break
		}
	}
	choose := func(moon, sun, other string) string {
		switch {
		case persona.ID == "seed-1" && persona.Name == "苍月千鹤":
			return moon
		case persona.ID == "seed-2" && persona.Name == "白昼·艾尔":
			return sun
		default:
			return other
		}
	}
	text = strings.ToLower(text)
	for _, scene := range sampleScenes {
		for _, word := range scene.words {
			if strings.Contains(text, word) {
				line := choose(scene.moon, scene.sun, scene.other)
				if line != last {
					return line
				}
				break
			}
		}
	}
	line := choose("「慢慢说。」千鹤合上手里的书，用一片银杏叶夹住书页。", "「再说一点吧！」艾尔托着下巴，连桌边的小灯都凑了过来。", persona.Name+"停下手里的事。「后来呢？」")
	if line == last {
		return choose("「若是你，会怎样选？」她的手指停在杯沿上。", "「要不要试一试？我可以帮你。」", "「那一刻，你在想什么？」")
	}
	return line
}
