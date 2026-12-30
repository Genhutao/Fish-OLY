//go:build bundle

package main

import (
	"embed"
	"io/fs"
)

// Only production builds bundle the UI. Unit tests don't need node_modules
// or frontend/dist in a fresh clone.
//
//go:embed frontend/dist/index.html frontend/dist/assets
var frontend embed.FS

func init() {
	var err error
	bundledUI, err = fs.Sub(frontend, "frontend/dist")
	if err != nil {
		panic(err)
	}
	defaultWebRoot = "@embedded"
}
