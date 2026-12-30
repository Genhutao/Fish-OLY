package main

import (
	_ "embed"
	"errors"
	"flag"
	"fmt"
	"html/template"
	"io"
	"net"
	"net/url"
	"os"
	"runtime"
	"strconv"
	"strings"
)

const title = "OLY Persona"

// Commands override the environment, which overrides the build-time origin.
var defaultServer = "http://127.0.0.1:8787/"

//go:embed offline.html
var offline string

type site struct {
	home     string
	recovery string
}

func main() {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if err := launch(os.Args[1:], os.Getenv("OLY_SERVER")); err != nil {
		showError(err)
		os.Exit(1)
	}
}

func launch(args []string, env string) error {
	options := flag.NewFlagSet("oly-persona", flag.ContinueOnError)
	options.SetOutput(io.Discard)
	if env == "" {
		env = defaultServer
	}
	address := options.String("server", env, "OLY server origin")
	if err := options.Parse(args); err != nil || options.NArg() != 0 {
		return errors.New("用法：oly-persona -server https://oly.example.com")
	}
	deployment, err := newSite(*address)
	if err != nil {
		return err
	}
	return runWindow(deployment)
}

func newSite(value string) (site, error) {
	u, err := url.Parse(value)
	if err != nil || !(u.Path == "" || u.EscapedPath() == "/") ||
		u.RawQuery != "" || u.ForceQuery || strings.Contains(value, "#") || origin(u) == "" {
		return site{}, errors.New("请使用 HTTPS 站点根地址，勿包含口令、路径或参数。本机联调可使用 http://127.0.0.1:8787/")
	}
	home := origin(u) + "/"
	page, err := template.New("offline").Parse(offline)
	if err != nil {
		return site{}, fmt.Errorf("连接页加载失败 %w", err)
	}
	var body strings.Builder
	if err := page.Execute(&body, home); err != nil {
		return site{}, fmt.Errorf("连接页生成失败 %w", err)
	}
	return site{home: home, recovery: body.String()}, nil
}

func (s site) allows(destination string) bool {
	u, err := url.Parse(destination)
	return err == nil && !strings.Contains(destination, "\\") && origin(u)+"/" == s.home
}

func (s site) externalLink(destination string) bool {
	u, err := url.Parse(destination)
	return err == nil && u.Scheme == "https" && !strings.Contains(destination, "\\") &&
		origin(u) != "" && origin(u)+"/" != s.home
}

func origin(u *url.URL) string {
	if u.Opaque != "" || u.User != nil || u.Host == "" || strings.HasSuffix(u.Host, ":") {
		return ""
	}
	host := strings.ToLower(u.Hostname())
	if u.Scheme != "https" && !(u.Scheme == "http" &&
		(host == "127.0.0.1" || host == "::1" || host == "localhost")) {
		return ""
	}
	if ip := net.ParseIP(host); ip != nil {
		if strings.Contains(host, ":") {
			host = "[" + ip.String() + "]"
		}
	} else if !validHostname(host) {
		return ""
	}
	port := u.Port()
	if port != "" {
		n, err := strconv.ParseUint(port, 10, 16)
		if err != nil || n == 0 {
			return ""
		}
		if !(u.Scheme == "https" && n == 443 || u.Scheme == "http" && n == 80) {
			host += ":" + strconv.Itoa(int(n))
		}
	}
	return u.Scheme + "://" + host
}

// Require ASCII hostnames (IDNs use their xn-- form). Escaped or malformed
// authorities must not compare equal under one parser but differ in a WebView.
func validHostname(host string) bool {
	if len(host) > 253 {
		return false
	}
	for _, label := range strings.Split(host, ".") {
		if len(label) == 0 || len(label) > 63 || label[0] == '-' || label[len(label)-1] == '-' {
			return false
		}
		for _, r := range label {
			if !(r >= 'a' && r <= 'z' || r >= '0' && r <= '9' || r == '-') {
				return false
			}
		}
	}
	return true
}
