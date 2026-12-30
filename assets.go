package main

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"fmt"
	"io/fs"
	"mime"
	"net/http"
	"os"
	"path"
	"strings"
	"sync"
	"time"
)

var bundledUI fs.FS
var defaultWebRoot = "frontend/dist"

type asset struct {
	raw  []byte
	gzip []byte
	etag string
	mime string
}

func loadAsset(root fs.FS, name string) (*asset, error) {
	data, err := fs.ReadFile(root, name)
	if err != nil {
		return nil, err
	}
	kind := mime.TypeByExtension(path.Ext(name))
	if kind == "" {
		kind = http.DetectContentType(data)
	}
	file := &asset{raw: data, mime: kind, etag: fmt.Sprintf(`"%x"`, sha256.Sum256(data))}
	if len(data) > 1024 && (strings.HasPrefix(kind, "text/") || strings.Contains(kind, "javascript") || strings.Contains(kind, "svg")) {
		var buf bytes.Buffer
		zw, _ := gzip.NewWriterLevel(&buf, gzip.BestSpeed)
		_, _ = zw.Write(data)
		if err = zw.Close(); err != nil {
			return nil, err
		}
		if buf.Len() < len(data) {
			file.gzip = buf.Bytes()
		}
	}
	return file, nil
}
func acceptsGzip(value string) bool {
	for _, item := range strings.Split(value, ",") {
		parts := strings.Split(strings.TrimSpace(item), ";")
		if !strings.EqualFold(parts[0], "gzip") {
			continue
		}
		for _, param := range parts[1:] {
			q := strings.TrimSpace(param)
			if strings.HasPrefix(q, "q=") && strings.Trim(q[2:], "0.") == "" {
				return false
			}
		}
		return true
	}
	return false
}

func serveAssets(root string) http.HandlerFunc {
	var files fs.FS = os.DirFS(root)
	embed := root == "@embedded"
	if embed {
		files = bundledUI
	}
	var cache sync.Map
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != "GET" && r.Method != "HEAD" {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		name := strings.TrimPrefix(r.URL.Path, "/")
		if name == "" {
			name = "index.html"
		} else if !strings.HasPrefix(name, "assets/") && name != "favicon.svg" {
			http.NotFound(w, r)
			return
		}
		if files == nil || !fs.ValidPath(name) || strings.ContainsAny(name, ":\\") {
			http.NotFound(w, r)
			return
		}
		// Never store failed or attacker-selected paths. Vite's hashed assets and
		// the immutable embedded index are safe to reuse. Re-read a dev index.
		cached, ok := cache.Load(name)
		var file *asset
		if ok {
			file = cached.(*asset)
		} else {
			var err error
			file, err = loadAsset(files, name)
			if err != nil {
				http.NotFound(w, r)
				return
			}
			if embed || strings.HasPrefix(name, "assets/") {
				cache.Store(name, file)
			}
		}
		h := w.Header()
		h.Set("Content-Type", file.mime)
		if strings.HasPrefix(name, "assets/") {
			h.Set("Cache-Control", "public, max-age=31536000, immutable")
		}
		data := file.raw
		etag := file.etag
		if file.gzip != nil {
			h.Set("Vary", "Accept-Encoding")
			if acceptsGzip(r.Header.Get("Accept-Encoding")) {
				h.Set("Content-Encoding", "gzip")
				etag = `"gz-` + etag[1:]
				data = file.gzip
			}
		}
		h.Set("ETag", etag)
		http.ServeContent(w, r, name, time.Time{}, bytes.NewReader(data))
	}
}
