package main

import (
	"context"
	"database/sql"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"oly-persona/internal/commerce"
)

func env(key, def string) string {
	if v := strings.TrimSpace(os.Getenv(key)); v != "" {
		return v
	}
	return def
}
func intEnv(key string) int {
	n, err := strconv.Atoi(env(key, "0"))
	if err != nil || n < 0 {
		log.Fatalf("invalid %s", key)
	}
	return n
}
func local(host string) bool { return host == "localhost" || net.ParseIP(host).IsLoopback() }
func endpointOK(value string, origin bool) bool {
	u, err := url.Parse(value)
	if err != nil || u.Hostname() == "" || u.User != nil || u.RawQuery != "" || u.Fragment != "" || (origin && u.Path != "") {
		return false
	}
	return u.Scheme == "https" || (u.Scheme == "http" && local(u.Hostname()))
}

func main() {
	addr := flag.String("listen", env("OLY_LISTEN", "127.0.0.1:8787"), "HTTP listen address")
	file := flag.String("db", env("OLY_DB", "data/oly.db"), "SQLite database")
	web := flag.String("web", env("OLY_WEB", defaultWebRoot), "compiled web assets")
	promote := flag.String("grant-admin", "", "grant admin privileges to an existing account and exit")
	revoke := flag.String("revoke-admin", "", "remove admin privileges and exit")
	backup := flag.String("backup", "", "write a verified live backup to a new file and exit")
	restore := flag.String("restore-from", "", "restore a trusted OLY backup into a new -db file and exit")
	flag.Parse()
	if (*backup != "" || *restore != "") && (*promote != "" || *revoke != "" || (*backup != "" && *restore != "")) {
		log.Fatal("choose one maintenance operation at a time")
	}
	if *restore != "" {
		if err := restoreDatabase(context.Background(), *restore, *file); err != nil {
			log.Fatal(err)
		}
		log.Print("database restored; previous sessions invalidated")
		return
	}
	if *backup != "" || *promote != "" || *revoke != "" {
		if _, err := os.Stat(*file); err != nil {
			log.Fatal(err)
		}
	}
	if *backup != "" {
		source, err := sql.Open("sqlite", *file)
		if err != nil {
			log.Fatal(err)
		}
		defer source.Close()
		if err = validateDatabase(context.Background(), source); err != nil {
			log.Fatal(err)
		}
		if err = backupDatabase(context.Background(), source, *backup); err != nil {
			log.Fatal(err)
		}
		log.Print("database backup verified")
		return
	}
	if *file != ":memory:" {
		if err := os.MkdirAll(filepath.Dir(*file), 0700); err != nil {
			log.Fatal(err)
		}
		f, err := os.OpenFile(*file, os.O_RDWR|os.O_CREATE, 0600)
		if err != nil {
			log.Fatal(err)
		}
		f.Close()
	}
	db, err := openDB(*file)
	if err != nil {
		log.Fatal(err)
	}
	defer db.Close()
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if *promote != "" || *revoke != "" {
		if *promote != "" && *revoke != "" {
			log.Fatal("choose only one admin operation")
		}
		if err = changeAdmin(ctx, db, *promote+*revoke, *promote != ""); err != nil {
			log.Fatal(err)
		}
		log.Print("role updated; previous sessions revoked")
		return
	}
	c := config{
		WebRoot: *web, Endpoint: env("OLY_MODEL_URL", "https://api.openai.com/v1"), Model: env("OLY_MODEL", "gpt-4o-mini"),
		Key: env("OLY_MODEL_KEY", ""), GithubToken: env("OLY_GITHUB_TOKEN", ""), SiteOrigin: strings.TrimRight(env("OLY_ORIGIN", ""), "/"),
		ClosedRegistration: env("OLY_REGISTRATION", "open") == "closed",
		Commerce: commerce.Config{WebhookSecret: env("OLY_PAYMENT_SECRET", ""), CheckoutURL: env("OLY_CHECKOUT_URL", ""),
			FreeDaily: intEnv("OLY_FREE_DAILY"), PlusDaily: intEnv("OLY_PLUS_DAILY"), PlusAmountFen: intEnv("OLY_PLUS_FEN")},
	}
	if !endpointOK(c.Endpoint, false) {
		log.Fatal("OLY_MODEL_URL must use HTTPS or loopback HTTP")
	}
	host, _, err := net.SplitHostPort(*addr)
	if err != nil {
		log.Fatal(err)
	}
	if c.SiteOrigin != "" && !endpointOK(c.SiteOrigin, true) {
		log.Fatal("invalid OLY_ORIGIN")
	}
	c.SecureCookie = strings.HasPrefix(c.SiteOrigin, "https://")
	c.DisableFeed = env("OLY_FEED", "open") == "closed"
	if prefix := env("OLY_TRUSTED_PROXY", ""); prefix != "" {
		c.TrustedProxy, err = netip.ParsePrefix(prefix)
		if err != nil || c.TrustedProxy.Bits() == 0 {
			log.Fatal("OLY_TRUSTED_PROXY must be a restricted proxy CIDR")
		}
	}
	if !local(host) && !c.SecureCookie {
		log.Fatal("set OLY_ORIGIN to the public HTTPS origin and place the server behind a TLS proxy")
	}
	if _, err = os.Stat(filepath.Join(*web, "index.html")); *web != "@embedded" && err != nil {
		log.Print("frontend assets missing; API-only mode (build the frontend to enable the UI)")
		c.WebRoot = ""
	}
	if c.Key == "" {
		log.Print("OLY_MODEL_KEY is unset, using clearly labelled sample replies")
	}
	s, err := newServer(db, c)
	if err != nil {
		log.Fatal(err)
	}
	if err = s.check(); err != nil {
		log.Fatal(err)
	}
	h := &http.Server{Addr: *addr, Handler: s.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 20 * time.Second, IdleTimeout: 75 * time.Second, MaxHeaderBytes: 32 << 10, BaseContext: func(net.Listener) context.Context { return ctx }}
	listener, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatal(err)
	}
	defer listener.Close()
	go s.scheduler(ctx)
	log.Printf("OLY Persona listening at %s", listener.Addr())
	done := make(chan error, 1)
	go func() { done <- h.Serve(listener) }()
	select {
	case <-ctx.Done():
		shutdown, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		if err = h.Shutdown(shutdown); err != nil {
			log.Print(err)
		}
	case err = <-done:
		if err != nil && err != http.ErrServerClosed {
			log.Fatal(fmt.Errorf("HTTP: %w", err))
		}
	}
}
