package world

// 人设卡的文件进出：识别并解析 OLY / 酒馆 V1 / V2 / V3 的 JSON 与 PNG 卡，
// 并能导出回酒馆 V2（JSON + PNG），与酒馆生态双向互通。
//
// PNG 卡机制（酒馆事实标准）：PNG 的 tEXt 块里放 keyword+文本，
//   keyword=chara → base64(JSON V1/V2 卡)，keyword=ccv3 → base64(JSON V3 卡)。
// 解析只按 chunk 结构走（8 字节签名 + [len][type][data][crc]*），不解码像素；
// 导出用 stdlib 生成一张纯色底图，再把 tEXt 块插到 IEND 之前。

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"hash/crc32"
	"image"
	"image/color"
	"image/png"
	"strings"
)

var pngSignature = []byte{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}

// ParseCardInput 把一份上传字节流解析成人设卡。支持：
//
//	PNG（tEXt: chara / ccv3）、酒馆 V1 扁平 JSON、V2/V3（spec 包裹）、OLY JSON。
func ParseCardInput(raw []byte) (*Card, error) {
	if bytes.HasPrefix(raw, pngSignature) {
		return parseCardPNG(raw)
	}
	var probe map[string]any
	if err := json.Unmarshal(raw, &probe); err != nil {
		return nil, fmt.Errorf("无法识别的卡片文件（既不是 PNG 也不是 JSON）: %w", err)
	}
	switch str(probe["spec"]) {
	case "chara_card_v3":
		data, _ := probe["data"].(map[string]any)
		return cardFromSTMap(data, "st-v3")
	case "chara_card_v2":
		data, _ := probe["data"].(map[string]any)
		return cardFromSTMap(data, "st-v2")
	case "oly.card":
		data, _ := probe["data"].(map[string]any)
		c, err := cardFromAnyMap(data)
		if err != nil {
			return nil, err
		}
		if c.Source == "" {
			c.Source = "oly"
		}
		return c, nil
	}
	// 没有 spec 包裹：先试 OLY 裸卡，再退回酒馆 V1 扁平结构，最后 Pygmalion 老格式。
	if c, err := cardFromAnyMap(probe); err == nil && c.Name != "" && c.ID != "" {
		c.Source = "oly"
		return c, nil
	}
	if str(probe["name"]) != "" {
		return cardFromSTMap(probe, "st-v1")
	}
	if str(probe["char_name"]) != "" { // Pygmalion gradio 老格式
		return cardFromSTMap(map[string]any{
			"name":        probe["char_name"],
			"description": probe["char_persona"],
			"first_mes":   probe["char_greeting"],
			"scenario":    probe["world_scenario"],
			"mes_example": probe["example_dialogue"],
		}, "st-v1")
	}
	return nil, fmt.Errorf("JSON 里没有可识别的角色卡字段")
}

// ── 酒馆 JSON → OLY Card ──────────────────────────────────────────────────

func cardFromSTMap(m map[string]any, source string) (*Card, error) {
	if m == nil {
		return nil, fmt.Errorf("卡片缺少 data 字段")
	}
	name := str(m["name"])
	if name == "" {
		return nil, fmt.Errorf("卡片缺少 name 字段")
	}
	c := &Card{
		Name:         name,
		Avatar:       str(m["avatar"]), // 酒馆卡头像在 PNG 里；JSON 卡带 URL 就收下
		Description:  str(m["description"]),
		Personality:  str(m["personality"]),
		Scenario:     str(m["scenario"]),
		FirstMes:     str(m["first_mes"]),
		MesExample:   str(m["mes_example"]),
		Notes:        str(m["creator_notes"]),
		SystemPrompt: str(m["system_prompt"]),
		PostHistory:  str(m["post_history_instructions"]),
		Creator:      str(m["creator"]),
		Version:      str(m["character_version"]),
		Source:       source,
	}
	c.Tags = strs(m["tags"])
	c.AltGreetings = strs(m["alternate_greetings"])
	// V3 的别名与分组问候。
	if v := str(m["nickname"]); v != "" && c.Name == "" {
		c.Name = v
	}
	c.AltGreetings = append(c.AltGreetings, strs(m["group_only_greetings"])...)

	// extensions：优先读 OLY 自己写入的锚点/说话风格（导出回环），其余原样保留。
	if ext, ok := m["extensions"].(map[string]any); ok {
		if oly, ok := ext["oly"].(map[string]any); ok {
			if v := str(oly["anchor"]); v != "" {
				c.Anchor = v
			}
			if v := str(oly["speech"]); v != "" {
				c.Speech = v
			}
		}
		c.Ext = ext
	}
	// character_book → 世界书条目。
	if book, ok := m["character_book"].(map[string]any); ok {
		if raw, ok := book["entries"].([]any); ok {
			for _, e := range raw {
				em, ok := e.(map[string]any)
				if !ok {
					continue
				}
				if enabled, ok := em["enabled"].(bool); ok && !enabled {
					continue // 酒馆里停用的条目不收
				}
				en := LoreEntry{
					Keys:     strs(em["keys"]),
					Content:  str(em["content"]),
					Name:     str(em["name"]),
					Constant: boolOfMap(em, "constant"),
					Priority: int(num(em["insertion_order"])),
				}
				if en.Name == "" {
					en.Name = str(em["comment"])
				}
				if en.Content != "" {
					c.Book = append(c.Book, en)
				}
			}
		}
	}
	return c, nil
}

// cardFromAnyMap 还原 OLY 裸卡 JSON（编辑器表单也走这里）。
func cardFromAnyMap(m map[string]any) (*Card, error) {
	raw, err := json.Marshal(m)
	if err != nil {
		return nil, err
	}
	var c Card
	if err := json.Unmarshal(raw, &c); err != nil {
		return nil, err
	}
	if c.Name == "" {
		return nil, fmt.Errorf("卡片缺少 name 字段")
	}
	return &c, nil
}

// ── PNG 解析 ──────────────────────────────────────────────────────────────

func parseCardPNG(raw []byte) (*Card, error) {
	chunks := pngTextChunks(raw)
	var chara, ccv3 string
	for _, kv := range chunks {
		switch kv[0] {
		case "ccv3":
			ccv3 = kv[1]
		case "chara":
			chara = kv[1]
		}
	}
	// V3 优先：字段是 V2 超集。
	for _, v := range []string{ccv3, chara} {
		if v == "" {
			continue
		}
		j, err := base64.StdEncoding.DecodeString(v)
		if err != nil {
			continue
		}
		c, err := ParseCardInput(j)
		if err == nil {
			c.Source = "st-png"
			return c, nil
		}
	}
	return nil, fmt.Errorf("PNG 里没有可识别的 chara/ccv3 人设数据")
}

// pngTextChunks 抽出全部 tEXt 块，返回 [keyword, text] 对。
// keyword 匹配大小写不敏感（酒馆实现如此）。
func pngTextChunks(raw []byte) [][2]string {
	out := [][2]string{}
	if len(raw) < 8 || !bytes.HasPrefix(raw, pngSignature) {
		return out
	}
	pos := 8
	for pos+12 <= len(raw) {
		length := int(uint32(raw[pos])<<24 | uint32(raw[pos+1])<<16 | uint32(raw[pos+2])<<8 | uint32(raw[pos+3]))
		typ := string(raw[pos+4 : pos+8])
		if length < 0 || pos+8+length+4 > len(raw) {
			break
		}
		if typ == "tEXt" {
			data := raw[pos+8 : pos+8+length]
			if i := bytes.IndexByte(data, 0); i > 0 {
				key := strings.ToLower(string(data[:i]))
				out = append(out, [2]string{key, string(data[i+1:])})
			}
		}
		pos += 8 + length + 4
	}
	return out
}

// ── 导出 ──────────────────────────────────────────────────────────────────

// ExportOLY 导出 OLY 格式（带 spec 包裹，导回 OLY 可无损还原）。
func ExportOLY(c *Card) ([]byte, error) {
	data := cardToAny(c)
	return json.Marshal(map[string]any{
		"spec": "oly.card", "spec_version": "1", "data": data,
	})
}

// ExportSTV2 导出酒馆 V2 JSON。OLY 特有字段（锚点/说话风格）进 extensions.oly，
// 导回 OLY 不丢；导入时保留的第三方扩展原样回带（spec 要求不得销毁未知扩展键）。
func ExportSTV2(c *Card) ([]byte, error) {
	return json.Marshal(map[string]any{
		"spec": "chara_card_v2", "spec_version": "2.0", "data": stCardData(c),
	})
}

// ExportSTV3 导出酒馆 V3 JSON（V2 超集）。PNG 卡的 ccv3 块用它。
func ExportSTV3(c *Card) ([]byte, error) {
	data := stCardData(c)
	data["nickname"] = c.Name
	data["group_only_greetings"] = []any{}
	data["assets"] = []any{}
	return json.Marshal(map[string]any{
		"spec": "chara_card_v3", "spec_version": "3.0", "data": data,
	})
}

// stCardData 组 V2/V3 共用的 data 层。
func stCardData(c *Card) map[string]any {
	oly := map[string]any{}
	if c.Anchor != "" {
		oly["anchor"] = c.Anchor
	}
	if c.Speech != "" {
		oly["speech"] = c.Speech
	}
	ext := map[string]any{}
	for k, v := range c.Ext { // 第三方扩展整包透传
		ext[k] = v
	}
	ext["oly"] = oly
	data := map[string]any{
		"name":        c.Name,
		"description": c.Description,
		"personality": c.Personality,
		"scenario":    c.Scenario,
		"first_mes":   c.FirstMes,
		"mes_example": c.MesExample,
		"extensions":  ext,
	}
	if len(c.AltGreetings) > 0 {
		data["alternate_greetings"] = c.AltGreetings
	}
	if c.Notes != "" {
		data["creator_notes"] = c.Notes
	}
	if c.SystemPrompt != "" {
		data["system_prompt"] = c.SystemPrompt
	}
	if c.PostHistory != "" {
		data["post_history_instructions"] = c.PostHistory
	}
	if len(c.Tags) > 0 {
		data["tags"] = c.Tags
	}
	if c.Creator != "" {
		data["creator"] = c.Creator
	}
	if c.Version != "" {
		data["character_version"] = c.Version
	}
	if len(c.Book) > 0 {
		entries := make([]any, 0, len(c.Book))
		for i, en := range c.Book {
			order := en.Priority
			if order == 0 {
				order = i
			}
			em := map[string]any{
				"keys": en.Keys, "content": en.Content,
				"extensions": map[string]any{}, "enabled": true,
				"insertion_order": order, "case_sensitive": false,
				"selective": true, "secondary_keys": []any{},
				"constant": en.Constant, "position": "before_char",
			}
			if en.Name != "" {
				em["name"] = en.Name
			}
			entries = append(entries, em)
		}
		data["character_book"] = map[string]any{
			"name": c.Name + " 的世界书", "entries": entries,
		}
	}
	return data
}

// ExportSTV2PNG 导出酒馆 PNG 卡（酒馆/RisuAI 直接可导）。
// 同时写 chara(V2) 与 ccv3(V3) 两个 tEXt 块，与酒馆官方导出口径一致。
func ExportSTV2PNG(c *Card) ([]byte, error) {
	v2, err := ExportSTV2(c)
	if err != nil {
		return nil, err
	}
	v3, err := ExportSTV3(c)
	if err != nil {
		return nil, err
	}
	return wrapCardPNG(v2, v3)
}

// wrapCardPNG 生成一张纯色底图，把 V2/V3 JSON 卡 base64 后塞进 tEXt 块。
func wrapCardPNG(cardV2, cardV3 []byte) ([]byte, error) {
	img := image.NewNRGBA(image.Rect(0, 0, 400, 400))
	for y := 0; y < 400; y++ {
		for x := 0; x < 400; x++ {
			img.Set(x, y, color.NRGBA{R: 13, G: 13, B: 18, A: 255}) // OLY 面板底色
		}
	}
	var base bytes.Buffer
	if err := png.Encode(&base, img); err != nil {
		return nil, err
	}
	// 去掉 stdlib 输出末尾的 IEND 块（12 字节：len 4 + "IEND" 4 + crc 4），插完 tEXt 再补回。
	const iendLen = 12
	b := base.Bytes()
	if len(b) < iendLen || !bytes.Equal(b[len(b)-8:len(b)-4], []byte("IEND")) {
		return nil, fmt.Errorf("PNG 结构异常")
	}
	body := b[:len(b)-iendLen]

	chara := pngChunk("tEXt", append([]byte("chara\x00"), []byte(base64.StdEncoding.EncodeToString(cardV2))...))
	ccv3 := pngChunk("tEXt", append([]byte("ccv3\x00"), []byte(base64.StdEncoding.EncodeToString(cardV3))...))
	out := make([]byte, 0, len(body)+len(chara)+len(ccv3)+iendLen)
	out = append(out, body...)
	out = append(out, chara...)
	out = append(out, ccv3...)
	out = append(out, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82) // IEND 固定 CRC
	return out, nil
}

// pngChunk 组一个 PNG chunk：[len BE][type][data][crc32(type+data)]。
func pngChunk(typ string, data []byte) []byte {
	out := make([]byte, 8, 12+len(data))
	n := uint32(len(data))
	out[0], out[1], out[2], out[3] = byte(n>>24), byte(n>>16), byte(n>>8), byte(n)
	copy(out[4:], typ)
	out = append(out, data...)
	crc := crc32.ChecksumIEEE(out[4 : 8+len(data)])
	out = append(out, byte(crc>>24), byte(crc>>16), byte(crc>>8), byte(crc))
	return out
}

func boolOfMap(m map[string]any, key string) bool {
	if m == nil {
		return false
	}
	v, _ := m[key].(bool)
	return v
}
