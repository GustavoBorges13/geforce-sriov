package geforcesriov

import "embed"

// DriverPatches embeds the host driver source patches (driver-patches/*.patch).
//
//go:embed driver-patches/*.patch
var DriverPatches embed.FS

// SystemdUnits embeds the systemd unit and drop-in templates
// (systemd/*.in and systemd/*/*.in).
//
//go:embed systemd/*.in systemd/*/*.in
var SystemdUnits embed.FS
