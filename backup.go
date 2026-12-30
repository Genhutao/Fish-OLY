package main

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"os"
	"path/filepath"
)

// backupDatabase uses SQLite's snapshot mechanism, never copies a live WAL
// database as independent files, and refuses to overwrite an existing path.
func backupDatabase(ctx context.Context, db *sql.DB, to string) (err error) {
	if to == "" || to == ":memory:" {
		return errors.New("a new backup file is required")
	}
	path, err := filepath.Abs(to)
	if err != nil {
		return err
	}
	if err = os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return err
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	if err = f.Close(); err != nil {
		return err
	}
	defer func() {
		if err != nil {
			_ = os.Remove(path)
		}
	}()
	if _, err = db.ExecContext(ctx, "VACUUM INTO ?", path); err != nil {
		return err
	}
	copyDB, err := sql.Open("sqlite", path)
	if err != nil {
		return err
	}
	defer copyDB.Close()
	return validateDatabase(ctx, copyDB)
}
func validateDatabase(ctx context.Context, db *sql.DB) error {
	var result string
	if err := db.QueryRowContext(ctx, "PRAGMA integrity_check").Scan(&result); err != nil {
		return err
	}
	if result != "ok" {
		return errors.New("SQLite integrity check failed")
	}
	var count int
	if err := db.QueryRowContext(ctx, "SELECT count(*) FROM pragma_foreign_key_check").Scan(&count); err != nil {
		return err
	}
	if count != 0 {
		return fmt.Errorf("orphaned rows: %d", count)
	}
	if err := db.QueryRowContext(ctx, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN ('users','worlds','messages','sessions','billing_usage','billing_orders')").Scan(&count); err != nil {
		return err
	}
	if count != 6 {
		return errors.New("not an OLY service backup")
	}
	return nil
}

func restoreDatabase(ctx context.Context, source, to string) error {
	info, err := os.Stat(source)
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Size() == 0 {
		return errors.New("expected a regular backup file")
	}
	src, err := sql.Open("sqlite", source)
	if err != nil {
		return err
	}
	defer src.Close()
	if err = validateDatabase(ctx, src); err != nil {
		return err
	}
	if err = backupDatabase(ctx, src, to); err != nil {
		return err
	}
	// Migrate the copy, never the source. Older snapshots may predate
	// recovery_codes and the conversation directory.
	dest, err := openDB(to)
	if err != nil {
		return err
	}
	defer dest.Close()
	// Never reactivate tokens captured before a device was revoked.
	if _, err = dest.ExecContext(ctx, "BEGIN IMMEDIATE; DELETE FROM sessions; DELETE FROM recovery_codes; COMMIT;"); err != nil {
		return err
	}
	return validateDatabase(ctx, dest)
}
