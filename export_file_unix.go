//go:build !windows

package main

import "os"

// The only reference to the temporary file is our open descriptor. Even a
// process crash releases the data, and there is no pathname to reopen.
func newExportFile() (*os.File, error) {
	f, err := os.CreateTemp("", "oly-export-*") // Exclusive creation, mode 0600.
	if err != nil {
		return nil, err
	}
	if err := os.Remove(f.Name()); err != nil {
		// Fail before writing any account data.
		f.Close()
		return nil, err
	}
	return f, nil
}
