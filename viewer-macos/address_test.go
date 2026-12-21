package main

import (
	"strings"
	"testing"
)

func TestParseAddress(t *testing.T) {
	for in, want := range map[string]string{
		" https://box.tail.ts.net:7443 ":    "https://box.tail.ts.net:7443",
		"box.tail.ts.net:7443":              "https://box.tail.ts.net:7443",
		"http://100.64.0.1:7443/?token=abc": "http://100.64.0.1:7443/?token=abc",
	} {
		u, err := parseAddress(in)
		if err != nil || u.String() != want {
			t.Errorf("%q: got %v, %v", in, u, err)
		}
	}
	for _, in := range []string{"", "file:///etc/passwd", "javascript://x", "http://", "http://a b/?token=secret"} {
		if _, err := parseAddress(in); err == nil {
			t.Errorf("%q: no error", in)
		} else if strings.Contains(err.Error(), "secret") {
			t.Errorf("%q: the error shows the token", in)
		}
	}
}

func TestStaysInApp(t *testing.T) {
	home, _ := parseAddress("http://box:7443/?token=a")
	for target, want := range map[string]bool{
		"http://box:7443/":          true,
		"https://BOX/":              true,
		"about:blank":               true,
		"blob:http://box:7443/1":    true,
		"https://example.com/box":   false,
		"https://box.example.com/":  false,
		"http://box@example.com/":   false,
		"file:///etc/passwd":        false,
		"blob:https://example.com/": false,
	} {
		if got := staysInApp(target, home); got != want {
			t.Errorf("%s: got %v", target, got)
		}
	}
}
