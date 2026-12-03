package sys

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"syscall"
)

// AtomicWriteFile writes data to a temporary file in the same directory as path,
// fsyncs it, sets perm, and atomically renames it into place.
func AtomicWriteFile(path string, data []byte, perm fs.FileMode) error {
	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".geforce-sriov-tmp-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()

	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Chmod(perm); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		return err
	}
	cleanup = false
	return nil
}

// FileSHA256 computes the lowercase hex SHA-256 digest of a file via h.ReadFile.
func FileSHA256(h Host, path string) (string, error) {
	data, err := h.ReadFile(path)
	if err != nil {
		return "", err
	}
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:]), nil
}

// ReadTrimmed reads path via h.ReadFile and returns its contents trimmed of
// leading and trailing whitespace.
func ReadTrimmed(h Host, path string) (string, error) {
	data, err := h.ReadFile(path)
	if err != nil {
		return "", err
	}
	return strings.TrimSpace(string(data)), nil
}

// UnameRelease returns the host's kernel release string (alias for h.KernelRelease).
func UnameRelease(h Host) (string, error) {
	return h.KernelRelease()
}

// RunLock acquires the default non-blocking process lock (/run/geforce-sriov/lock).
func RunLock(h Host) (func(), error) {
	return AcquireLock(h, h.RootPath("run", "geforce-sriov", "lock"))
}

// AcquireLock acquires a non-blocking exclusive flock on path.
// Returns ErrBusy if another process already holds the lock.
func AcquireLock(h Host, path string) (func(), error) {
	if fh, ok := h.(*FakeHost); ok {
		return fh.acquireLock(path)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, fmt.Errorf("create lock dir: %w", err)
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) || errors.Is(err, syscall.EAGAIN) {
			return nil, ErrBusy
		}
		return nil, err
	}
	released := false
	return func() {
		if released {
			return
		}
		released = true
		_ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN)
		_ = f.Close()
	}, nil
}
