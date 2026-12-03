// SPDX-License-Identifier: MIT

package status

import (
	"bytes"
	"context"
	"flag"
	"fmt"
	"io"
	"path/filepath"
	"regexp"
	"strings"

	"github.com/noon-at-cgn/geforce-sriov/internal/devices"
	"github.com/noon-at-cgn/geforce-sriov/internal/sys"
	"github.com/noon-at-cgn/geforce-sriov/internal/vm"
)

// ReportOptions configures RunReport.
type ReportOptions struct {
	OutFile    string
	WindowsVM  string
	ConfigPath string
	Version    string
}

var (
	reLicenLine = regexp.MustCompile(`(?i)licen`)
	reUUID      = regexp.MustCompile(`\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b`)
	reMAC       = regexp.MustCompile(`\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b`)
	reIPv4      = regexp.MustCompile(`\b(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(?:\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}\b`)
	// Match full 8-group IPv6 or compressed :: IPv6; never matches 4-field PCI BDFs like 0000:03:00.0.
	reIPv6Full  = regexp.MustCompile(`\b(?:[0-9a-fA-F]{1,4}:){7}[0-9a-fA-F]{1,4}\b`)
	reIPv6Short = regexp.MustCompile(`(?:\b[0-9a-fA-F]{1,4}(?::[0-9a-fA-F]{1,4})*::(?:[0-9a-fA-F]{1,4}(?::[0-9a-fA-F]{1,4})*)?\b|::[0-9a-fA-F]{1,4}(?::[0-9a-fA-F]{1,4})*\b)`)
	reHomeUser  = regexp.MustCompile(`/home/[A-Za-z0-9._-]+`)
)

// Sanitize redacts identifying host metadata (IPv4/IPv6, MACs, UUIDs, hostname,
// usernames) and removes every line matching (?i)licen (strict public boundary).
func Sanitize(text string, secrets ...string) string {
	lines := strings.Split(text, "\n")
	kept := make([]string, 0, len(lines))
	for _, line := range lines {
		if reLicenLine.MatchString(line) {
			continue
		}
		line = reUUID.ReplaceAllString(line, "<uuid>")
		line = reMAC.ReplaceAllString(line, "<mac>")
		line = reIPv6Full.ReplaceAllString(line, "<ipv6>")
		line = reIPv6Short.ReplaceAllString(line, "<ipv6>")
		line = reIPv4.ReplaceAllString(line, "<ip>")
		line = reHomeUser.ReplaceAllString(line, "/home/<user>")
		kept = append(kept, line)
	}
	out := strings.Join(kept, "\n")
	for _, s := range secrets {
		s = strings.TrimSpace(s)
		if len(s) < 3 || s == "root" || s == "localhost" {
			continue
		}
		out = strings.ReplaceAll(out, s, "<redacted>")
	}
	return out
}

// RunReportArgs parses CLI flags for `geforce-sriov report` and executes RunReport.
func RunReportArgs(ctx context.Context, h sys.Host, version string, args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("report", flag.ContinueOnError)
	fs.SetOutput(stderr)
	var opts ReportOptions
	opts.Version = version
	fs.StringVar(&opts.OutFile, "out", "", "write sanitized report to FILE instead of stdout")
	fs.StringVar(&opts.WindowsVM, "windows-vm", "", "include Windows guest HAGS status for Proxmox VMID")
	fs.StringVar(&opts.ConfigPath, "config", "", "override config file path")

	if err := fs.Parse(reorderFlags(args, map[string]bool{
		"--out":        true,
		"--windows-vm": true,
		"--config":     true,
	})); err != nil {
		if err == flag.ErrHelp {
			return ExitOK
		}
		return ExitUsage
	}
	if fs.NArg() > 0 {
		fmt.Fprintf(stderr, "geforce-sriov report: unexpected argument %q\n", fs.Arg(0))
		fmt.Fprintln(stderr, "Usage: geforce-sriov report [--out FILE] [--windows-vm VMID]")
		return ExitUsage
	}
	return RunReport(ctx, h, opts, stdout, stderr)
}

// RunReport gathers host diagnostics, sanitizes them, and writes to stdout or --out.
func RunReport(ctx context.Context, h sys.Host, opts ReportOptions, stdout, stderr io.Writer) int {
	ver := opts.Version
	if ver == "" {
		ver = devices.Version
	}

	var buf bytes.Buffer
	writeSection := func(title string) {
		fmt.Fprintf(&buf, "\n=== %s ===\n", title)
	}

	kver, _ := h.KernelRelease()
	osName := readOSPrettyName(h)
	fmt.Fprintf(&buf, "geforce-sriov diagnostic report\n")
	fmt.Fprintf(&buf, "version: %s\n", ver)
	fmt.Fprintf(&buf, "date:    %s\n", h.Now().UTC().Format("2006-01-02T15:04:05Z"))
	fmt.Fprintf(&buf, "os:      %s\n", osName)
	fmt.Fprintf(&buf, "kernel:  %s\n", kver)

	// 1. status --verbose (including optional --windows-vm).
	writeSection("status --verbose")
	var statusErr bytes.Buffer
	RunStatus(ctx, h, StatusOptions{
		Verbose:    true,
		WindowsVM:  opts.WindowsVM,
		ConfigPath: opts.ConfigPath,
		Version:    ver,
	}, &buf, &statusErr)
	if statusErr.Len() > 0 {
		buf.Write(statusErr.Bytes())
	}

	// 2. check.
	writeSection("check")
	var chkErr bytes.Buffer
	RunCheck(ctx, h, CheckOptions{ConfigPath: opts.ConfigPath}, &buf, &chkErr)
	if chkErr.Len() > 0 {
		buf.Write(chkErr.Bytes())
	}

	// 3. lspci -nnD.
	writeSection("lspci -nnD")
	if res, err := h.Run(ctx, "lspci", "-nnD"); err == nil && res.ExitCode == 0 {
		buf.WriteString(boundLines(res.Stdout, 200))
	} else {
		buf.WriteString("(lspci unavailable)\n")
	}

	// 4. nvidia-smi vgpu -q (stripping VM Name and VM UUID lines).
	writeSection("nvidia-smi vgpu -q")
	if res, err := h.Run(ctx, "nvidia-smi", "vgpu", "-q"); err == nil && res.ExitCode == 0 {
		buf.WriteString(stripNvidiaSMIVMIdentity(boundLines(res.Stdout, 300)))
	} else {
		buf.WriteString("(nvidia-smi vgpu -q unavailable)\n")
	}

	// 5. VM summary (reusing internal/vm backend).
	writeSection("vms")
	writeVMSummary(ctx, h, &buf)

	// 6. Bounded kernel / daemon logs.
	writeSection("dmesg (filtered)")
	if res, err := h.Run(ctx, "dmesg", "--ctime"); err == nil && res.ExitCode == 0 {
		buf.WriteString(filterRelevantLogs(res.Stdout, 150))
	} else if res, err := h.Run(ctx, "dmesg"); err == nil && res.ExitCode == 0 {
		buf.WriteString(filterRelevantLogs(res.Stdout, 150))
	} else {
		buf.WriteString("(dmesg unavailable)\n")
	}

	writeSection("journalctl (vGPU units)")
	if res, err := h.Run(ctx, "journalctl", "-b", "--no-pager", "-n", "120",
		"-u", "geforce-sriov-livepatch.service",
		"-u", "geforce-sriov-activate.service",
		"-u", "geforce-sriov-activate-finish.service",
		"-u", "nvidia-vgpud.service",
		"-u", "nvidia-vgpu-mgr.service"); err == nil && res.ExitCode == 0 {
		buf.WriteString(boundLines(res.Stdout, 150))
	} else {
		buf.WriteString("(journalctl unavailable)\n")
	}

	// Gather secrets to redact (hostname, current user, sudo user).
	var secrets []string
	if hostName, err := h.Hostname(); err == nil && hostName != "" {
		secrets = append(secrets, hostName)
		if short, _, ok := strings.Cut(hostName, "."); ok && short != "" {
			secrets = append(secrets, short)
		}
	}
	for _, envKey := range []string{"SUDO_USER", "USER", "LOGNAME"} {
		if u := h.Getenv(envKey); u != "" {
			secrets = append(secrets, u)
		}
	}

	sanitized := Sanitize(buf.String(), secrets...)

	if opts.OutFile != "" {
		if err := h.MkdirAll(filepath.Dir(opts.OutFile), 0o755); err != nil {
			fmt.Fprintf(stderr, "geforce-sriov report: create dir for %s: %v\n", opts.OutFile, err)
			return ExitFail
		}
		if err := h.AtomicWriteFile(opts.OutFile, []byte(sanitized), 0o644); err != nil {
			fmt.Fprintf(stderr, "geforce-sriov report: write %s: %v\n", opts.OutFile, err)
			return ExitFail
		}
		fmt.Fprintf(stdout, "Wrote sanitized diagnostic report to %s\n", opts.OutFile)
		return ExitOK
	}

	_, _ = io.WriteString(stdout, sanitized)
	return ExitOK
}

func readOSPrettyName(h sys.Host) string {
	data, err := h.ReadFile(rootRel(h, "/etc/os-release"))
	if err != nil {
		return "unknown"
	}
	for _, raw := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(raw, "PRETTY_NAME=") {
			return strings.Trim(strings.TrimPrefix(raw, "PRETTY_NAME="), "\"'")
		}
	}
	return "Linux"
}

func stripNvidiaSMIVMIdentity(raw string) string {
	var b strings.Builder
	for _, line := range strings.Split(raw, "\n") {
		trimmed := strings.TrimSpace(line)
		if strings.HasPrefix(trimmed, "VM Name") || strings.HasPrefix(trimmed, "VM UUID") {
			continue
		}
		b.WriteString(line)
		b.WriteByte('\n')
	}
	return b.String()
}

func writeVMSummary(ctx context.Context, h sys.Host, out *bytes.Buffer) {
	backend, err := vm.DetectBackend(h, "")
	if err != nil {
		fmt.Fprintf(out, "hypervisor: unknown (%v)\n", err)
		return
	}
	fmt.Fprintf(out, "hypervisor: %s\n", backend.Kind())
	vms, err := backend.ListVMs(ctx)
	if err != nil {
		fmt.Fprintf(out, "(could not list VMs: %v)\n", err)
		return
	}
	attached := 0
	for _, v := range vms {
		if len(v.HostPCIs) == 0 && !v.ISOAttached {
			continue
		}
		attached++
		state := "stopped"
		if v.Running {
			state = "running"
		}
		var pcis []string
		for _, a := range v.HostPCIs {
			pcis = append(pcis, fmt.Sprintf("%s=%s(mdev=%d,pcie=%t)", a.Slot, a.VF, a.MdevType, a.PCIe))
		}
		fmt.Fprintf(out, "  vm#%d: state=%s machine=%s bios=%s iso=%t pcis=[%s]\n",
			attached, state, v.Machine, v.BIOS, v.ISOAttached, strings.Join(pcis, ", "))
	}
	if attached == 0 {
		out.WriteString("  (no VMs with vGPU VFs or guest-tools ISO)\n")
	}
}

var relevantLogTokens = []string{
	"geforce_sriov",
	"NVRM",
	"nvidia",
	"vgpu",
	"AER",
	"DMAR",
	"vfio",
	"Xid",
}

func filterRelevantLogs(raw string, maxLines int) string {
	var matched []string
	for _, line := range strings.Split(raw, "\n") {
		for _, tok := range relevantLogTokens {
			if strings.Contains(line, tok) {
				matched = append(matched, line)
				break
			}
		}
	}
	if len(matched) == 0 {
		return "(no matching lines)\n"
	}
	if len(matched) > maxLines {
		matched = matched[len(matched)-maxLines:]
	}
	return strings.Join(matched, "\n") + "\n"
}

func boundLines(raw string, maxLines int) string {
	lines := strings.Split(strings.TrimRight(raw, "\n"), "\n")
	if len(lines) == 1 && lines[0] == "" {
		return "(empty)\n"
	}
	if len(lines) > maxLines {
		lines = lines[len(lines)-maxLines:]
	}
	return strings.Join(lines, "\n") + "\n"
}
