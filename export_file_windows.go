package main

import (
	"os"
	"path/filepath"
	"syscall"

	"github.com/google/uuid"
)

// No sharing: other processes cannot reopen the export, even if the temp
// directory has inherited permissive ACLs. Windows deletes it on last close,
// including when the service process exits unexpectedly.
func newExportFile() (*os.File, error) {
	const fileFlagDeleteOnClose = 0x04000000 // Win32 FILE_FLAG_DELETE_ON_CLOSE
	name := filepath.Join(os.TempDir(), "oly-export-"+uuid.NewString())
	path, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return nil, err
	}
	h, err := syscall.CreateFile(path, syscall.GENERIC_READ|syscall.GENERIC_WRITE,
		0, nil, syscall.CREATE_NEW, syscall.FILE_ATTRIBUTE_NORMAL|fileFlagDeleteOnClose, 0)
	if err != nil {
		return nil, err
	}
	return os.NewFile(uintptr(h), name), nil
}
