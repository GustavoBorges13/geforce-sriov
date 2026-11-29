/* SPDX-License-Identifier: MIT */
/* Finding NVIDIA's vGPU software download, and fetching NVIDIA's public kernel module source (src/inputs.c). */
#ifndef GS_INPUTS_H
#define GS_INPUTS_H

#include <stddef.h>

#include "gs_lifecycle.h"

/* GS_INPUT_OTHER_KVM: NVIDIA's download for another distribution (include/gs_bundle.h); reported, never used. */
enum gs_input_state { GS_INPUT_FOUND, GS_INPUT_OTHER_KVM };

struct gs_input_hit {
	char path[GS_PATH_MAX];
	enum gs_input_state state;
};

/*
 * The directories setup scans, in order: the current directory, $HOME, the home of root, the home
 * of $SUDO_USER, Downloads in each of those homes, /root and /tmp. A directory is listed once. Returns the count (at most max).
 */
unsigned gs_inputs_default_dirs(char dirs[][GS_PATH_MAX], unsigned max);

/*
 * Scan dirs for NVIDIA's vGPU software for Linux KVM, three levels deep: a file in a directory of dirs is level 1, a file in a
 * directory inside it is level 2 and in one inside that, level 3. The download is found by its name alone, nothing is hashed:
 * a file NVIDIA-GRID-Linux-KVM-<v>-<v>-<v>.zip, or a directory of that name without .zip that holds Host_Drivers/; the download
 * for another distribution is a GS_INPUT_OTHER_KVM hit. Returns the number of hits stored (at most max), FOUND ones first,
 * newest host version first, then by path.
 */
unsigned gs_inputs_scan(const char *const dirs[], unsigned ndirs, struct gs_input_hit *out, unsigned max);

/* "curl" or "wget", the first one found on PATH; NULL when neither exists. */
const char *gs_inputs_fetch_tool(void);

/*
 * What fetch runs a program through; tests replace it. run gets the argument vector of the
 * download program and returns its exit status. NULL run uses the real helper.
 * allow_http lets a plain http:// address through; only tests set it.
 */
struct gs_fetch_io {
	int (*run)(const char *const argv[]);
	int allow_http;
};

/*
 * Fetch NVIDIA's public kernel module source of the table row into dest_dir (it exists, mode 0700, made by the caller) over TLS
 * only, then check the file's SHA-256 against the row's digest. The download goes to a temporary
 * name (the last two argv words of the download program are the output path and the address); a
 * file that does not match is deleted. Returns 0 with the final path in path_out (GS_PATH_MAX), or
 * -1 with a plain one-line reason in why. It never retries and never leaves a partial or
 * unchecked file. io may be NULL.
 */
int gs_nvkms_fetch(const struct gs_confirmed_version *row, const char *dest_dir, const struct gs_fetch_io *io, char *path_out,
		   char *why, size_t whylen);

/*
 * The download behind it, for any file: fetch url (https only) into dest_dir (it exists), check the
 * file's SHA-256 against sha (64 hex digits), and name the file after the last part of the address.
 * Same contract as gs_nvkms_fetch: 0 with the final path in path_out (GS_PATH_MAX), or -1 with a
 * plain reason in why; a partial or unchecked file is never left behind.
 */
int gs_fetch_url(const char *url, const char *sha, const char *dest_dir, const struct gs_fetch_io *io, char *path_out, char *why,
		 size_t whylen);

/* A short plain description for a screen, like "NVIDIA's open kernel module source 580.159.03". No size is claimed. */
void gs_nvkms_describe(const struct gs_confirmed_version *row, char *buf, size_t len);

#endif
