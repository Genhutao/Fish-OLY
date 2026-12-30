package main

import (
	"strings"
	"testing"
)

func TestServerOrigin(t *testing.T) {
	for input, want := range map[string]string{
		"https://OLY.Example:443":   "https://oly.example/",
		"https://oly.example:8443/": "https://oly.example:8443/",
		"http://localhost:80":       "http://localhost/",
		"http://127.0.0.1:8787/":    "http://127.0.0.1:8787/",
		"http://[::1]:8787":         "http://[::1]:8787/",
	} {
		s, err := newSite(input)
		if err != nil || s.home != want || !strings.Contains(s.recovery, "href=\""+want+"\"") {
			t.Errorf("%q => %q, %v", input, s.home, err)
		}
	}
}

func TestRejectUnsafeConfiguration(t *testing.T) {
	for _, input := range []string{
		"", "https://", "file:///etc/hosts", "https://user:pass@oly.example/",
		"https://oly.example:/", "https://oly.example:0/", "https://oly.example:65536/",
		"https://oly.example/a", "https://oly.example?key=x", "https://oly.example/#/chat",
		"http://192.168.0.1", "http://localhost.example/", "https://%65xample.org/",
		"https://[::1%25lo]/", "data:text/html,x", "https://bad host", "https://no..example",
		"http://127.0.0.1@outside/", "https://outside\\@oly.example", "//example.org",
	} {
		if _, err := newSite(input); err == nil {
			t.Errorf("accepted invalid server %q", input)
		}
	}
}

func TestNavigation(t *testing.T) {
	s, err := newSite("https://oly.example")
	if err != nil {
		t.Fatal(err)
	}
	for _, to := range []string{
		"https://OLY.example:443/#/chat?c=test", "https://oly.example/assets/one",
		"https://oly.example/?next=https://other.example",
	} {
		if !s.allows(to) {
			t.Errorf("blocked %q", to)
		}
	}
	for _, to := range []string{
		"https://oly.example.org/", "http://oly.example/", "https://oly.example:4443",
		"https://oly.example@outside.example/", "https://outside@oly.example/",
		"https://outside.example\\@oly.example", "//oly.example/", "file:///tmp/notes",
		"javascript:void(0)", "data:text/html,test", "intent://oly.example/",
	} {
		if s.allows(to) {
			t.Errorf("allowed %q", to)
		}
	}
}

func TestExternalLink(t *testing.T) {
	s, err := newSite("https://oly.example")
	if err != nil {
		t.Fatal(err)
	}
	if !s.externalLink("https://pay.example/checkout?id=123") {
		t.Fatal("checkout rejected")
	}
	for _, to := range []string{"https://oly.example/", "http://pay.example/", "file:///a",
		"intent://oly.example/", "https://u:p@pay.example/", "javascript:alert(1)"} {
		if s.externalLink(to) {
			t.Errorf("handed off %q", to)
		}
	}
}
