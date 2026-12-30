package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"io"
	"net/http"
	"strings"
	"time"
)

type openAIRequest struct {
	Model            string              `json:"model"`
	Messages         []map[string]string `json:"messages"`
	MaxTokens        int                 `json:"max_tokens"`
	Temperature      float64             `json:"temperature"`
	TopP             float64             `json:"top_p,omitempty"`
	PresencePenalty  float64             `json:"presence_penalty,omitempty"`
	FrequencyPenalty float64             `json:"frequency_penalty,omitempty"`
	Stream           bool                `json:"stream,omitempty"`
	StreamOptions    *streamOptions      `json:"stream_options,omitempty"`
}
type streamOptions struct {
	Include bool `json:"include_usage"`
}
type textPart struct {
	Content string `json:"content"`
}
type completion struct {
	Choices []struct {
		Message textPart `json:"message"`
		Delta   textPart `json:"delta"`
		Finish  string   `json:"finish_reason"`
	} `json:"choices"`
	Usage struct {
		Input  int `json:"prompt_tokens"`
		Output int `json:"completion_tokens"`
	} `json:"usage"`
	Error json.RawMessage `json:"error"`
}

// No redirect may forward server credentials to a different service.
var upstream = &http.Client{Timeout: 75 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
var modelFailure = fail(502, "model_error", "模型服务暂时不可用，本次未扣减额度")

func (a *App) callAI(settings AppSettings, messages []map[string]string) (string, error) {
	payload := openAIRequest{Model: settings.Model, Messages: messages, MaxTokens: settings.MaxTokens, Temperature: settings.Temperature,
		TopP: settings.TopP, PresencePenalty: settings.PresencePenalty, FrequencyPenalty: settings.FrequencyPenalty}
	if a.onDelta != nil {
		payload.Stream = true
		payload.StreamOptions = &streamOptions{Include: true}
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return "", err
	}
	req, err := http.NewRequestWithContext(a.ctx, http.MethodPost, strings.TrimRight(settings.APIEndpoint, "/")+"/chat/completions", bytes.NewReader(body))
	if err != nil {
		return "", modelFailure
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Authorization", "Bearer "+settings.APIKey)
	if payload.Stream {
		req.Header.Set("Accept", "text/event-stream")
	}
	resp, err := upstream.Do(req)
	if err != nil {
		return "", modelFailure
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", modelFailure
	}
	a.providerCalls++
	var out strings.Builder
	var inputTokens, outputTokens int
	consume := func(raw []byte) error {
		var c completion
		if json.Unmarshal(raw, &c) != nil || (len(c.Error) > 0 && string(c.Error) != "null") {
			return modelFailure
		}
		if c.Usage.Input < 0 || c.Usage.Output < 0 || c.Usage.Input > 10000000 || c.Usage.Output > 10000000 {
			return modelFailure
		}
		// OpenAI-compatible streams may repeat cumulative usage more than once.
		inputTokens = max(inputTokens, c.Usage.Input)
		outputTokens = max(outputTokens, c.Usage.Output)
		if len(c.Choices) == 0 {
			return nil
		}
		part := c.Choices[0].Delta.Content
		if part == "" {
			part = c.Choices[0].Message.Content
		}
		if part == "" {
			return nil
		}
		if out.Len()+len(part) > 128<<10 {
			return modelFailure
		}
		out.WriteString(part)
		if a.onDelta != nil {
			return a.onDelta(part)
		}
		return nil
	}
	limited := io.LimitReader(resp.Body, 4<<20)
	if strings.HasPrefix(resp.Header.Get("Content-Type"), "text/event-stream") {
		scanner := bufio.NewScanner(limited)
		scanner.Buffer(make([]byte, 4096), 256<<10)
		complete := false
		for scanner.Scan() {
			line := strings.TrimSpace(scanner.Text())
			if !strings.HasPrefix(line, "data:") {
				continue
			}
			data := strings.TrimSpace(strings.TrimPrefix(line, "data:"))
			if data == "[DONE]" {
				complete = true
				break
			}
			if err := consume([]byte(data)); err != nil {
				return "", err
			}
		}
		if scanner.Err() != nil || !complete {
			return "", modelFailure
		}
	} else {
		raw, e := io.ReadAll(limited)
		if e != nil {
			return "", modelFailure
		}
		if err := consume(raw); err != nil {
			return "", err
		}
	}
	if strings.TrimSpace(out.String()) == "" {
		return "", modelFailure
	}
	a.tokensIn += inputTokens
	a.tokensOut += outputTokens
	return out.String(), nil
}
