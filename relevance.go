package main

import (
	"math"
	"strings"
	"unicode"
	"unicode/utf8"
)

// Favor full terms and adjacent Han characters over isolated characters. The
// vocabulary contains only the current question. A long conversation does not
// retain per-message embedding arrays or allocate a dictionary per memory.
type relevance struct {
	query  string
	grams  map[string]float64
	weight float64
}

func eachTerm(text string, fn func(string, float64)) {
	start := -1
	previous := -1
	for i, r := range text {
		asian := unicode.In(r, unicode.Han, unicode.Hiragana, unicode.Katakana, unicode.Hangul)
		if !asian && (unicode.IsLetter(r) || unicode.IsDigit(r)) {
			if start < 0 {
				start = i
			}
			previous = -1
			continue
		}
		if start >= 0 {
			fn(text[start:i], 1)
			start = -1
		}
		if asian {
			end := i + utf8.RuneLen(r)
			fn(text[i:end], .22)
			if previous >= 0 {
				fn(text[previous:end], 1)
			}
			previous = i
		} else {
			previous = -1
		}
	}
	if start >= 0 {
		fn(text[start:], 1)
	}
}

func analyze(query string) relevance {
	q := relevance{query: strings.TrimSpace(strings.ToLower(query)), grams: map[string]float64{}}
	eachTerm(q.query, func(term string, w float64) {
		if _, ok := q.grams[term]; !ok {
			q.grams[term] = w
			q.weight += w
		}
	})
	return q
}
func (q relevance) match(content string, tags []string) float64 {
	if q.query == "" {
		return 0
	}
	text := strings.ToLower(content)
	if strings.Contains(text, q.query) {
		return 1
	}
	for _, v := range tags {
		if strings.EqualFold(v, q.query) {
			return 1
		}
	}
	if q.weight == 0 {
		return 0
	}
	matched := 0.0
	total := 0.0
	seen := map[string]bool{}
	consume := func(term string, weight float64) {
		total += weight
		if score, ok := q.grams[term]; ok && !seen[term] {
			matched += score
			seen[term] = true
		}
	}
	eachTerm(text, consume)
	for _, tag := range tags {
		eachTerm(strings.ToLower(tag), consume)
	}
	if total == 0 {
		return 0
	}
	return .65*matched/q.weight + .35*matched/math.Sqrt(total*q.weight)
}
