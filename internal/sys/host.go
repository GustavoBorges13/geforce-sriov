package sys

import (
	"context"
	"errors"
	"io/fs"
	"time"
)

// DefaultLockPath is the flock path used to serialize mutating geforce-sriov commands.
const DefaultLockPath = "/run/geforce-sriov/lock"

// ErrBusy is returned when the process lock is already held by another geforce-sriov process.
var ErrBusy = errors.New("another geforce-sriov process is running")

// ExecResult captures bounded subprocess output and exit code.
type ExecResult struct {
	Stdout   string
	Stderr   string
	ExitCode int
}

// Host abstracts every OS, filesystem, sysfs, procfs, systemd, and subprocess boundary.
// RealHost executes against the live Linux host; FakeHost runs purely in memory.
type Host interface {
	// Filesystem
	ReadFile(path string) ([]byte, error)
	WriteFile(path string, data []byte, perm fs.FileMode) error
	AtomicWriteFile(path string, data []byte, perm fs.FileMode) error
	Stat(path string) (fs.FileInfo, error)
	Lstat(path string) (fs.FileInfo, error)
	Readlink(path string) (string, error)
	Symlink(oldname, newname string) error
	ReadDir(path string) ([]fs.DirEntry, error)
	Glob(pattern string) ([]string, error)
	MkdirAll(path string, perm fs.FileMode) error
	Remove(path string) error
	RemoveAll(path string) error
	Rename(oldpath, newpath string) error
	Chmod(path string, perm fs.FileMode) error
	Realpath(path string) (string, error)

	// Subprocess execution (always context-bounded)
	Run(ctx context.Context, name string, args ...string) (ExecResult, error)
	RunWithEnv(ctx context.Context, env []string, dir string, name string, args ...string) (ExecResult, error)
	RunStreaming(ctx context.Context, name string, args ...string) (int, error)
	LookPath(file string) (string, error)

	// Identity, Environment, Kernel, Time
	Geteuid() int
	Getenv(key string) string
	Hostname() (string, error)
	KernelRelease() (string, error)
	BootID() (string, error)
	Cmdline() (string, error)
	Now() time.Time
	Sleep(d time.Duration)
	IsTTY(fd int) bool

	// Systemd convenience helpers
	SystemdNotify(state string) error
	IsUnitActive(ctx context.Context, unit string) (bool, error)
	IsUnitEnabled(ctx context.Context, unit string) (bool, error)

	// Diagnostic path roots (default "/sys", "/proc", "/")
	SysfsPath(elem ...string) string
	ProcPath(elem ...string) string
	RootPath(elem ...string) string
}
