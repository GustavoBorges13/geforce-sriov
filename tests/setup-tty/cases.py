# SPDX-License-Identifier: MIT
"""The scripted terminal sessions of setup. Each case names the failure it detects."""
import os
import sys
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import Failure, Pipe, Session, check  # noqa: E402

HOST = os.environ["GS_SETUP_TTY_HOST"]


def case_common_path():
    """Detects: a common path that asks more than one question, or hides the plan, or shows a flag a default host does not need,
    or asks about the compatibility report at the end instead of naming it in one line before the next step (C7)."""
    s = Session(HOST, "ada")
    try:
        s.expect("This host")
        s.expect("Recommended plan")
        s.expect("This takes a few minutes. Setup tells you at the end whether a reboot is needed.")
        s.expect("1) Proceed with this plan (default, just press Enter)")
        s.expect("\n> ")
        s.send("")
        s.expect("== Checking this host")
        s.expect("== Installing")
        s.expect("== Starting the VFs")
        s.expect("== Checking the VFs")
        s.expect("Done. Every selected VF is ready.")
        s.expect("To repeat this setup without questions, run:\n  sudo geforce-sriov setup --no-prompt")
        s.expect("Later, after your first VM runs, please share a compatibility report: sudo geforce-sriov report")
        s.expect("Next: stop a VM, then run: sudo geforce-sriov vm attach VM")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        before = s.since_start_until("== Checking this host")
        check(before.count("\n> ") == 1, "questions before the first step: %d" % before.count("\n> "), s)
        check(s.text.count("\n> ") == 1, "a question after the plan question: %d" % s.text.count("\n> "), s)
        check("compatibility report" not in before, "the opening asks for a report: " + before, s)
        check(" report" not in s.log(), "a report step ran: " + s.log(), s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--vfs" not in again, "the repeat command carries a default: " + again, s)
    finally:
        s.cleanup()


def case_customize():
    """Detects: a Customize answer lost between the page, the plan, the steps and the printed command (per-GPU count, type and
    scheduler, D168: the second GPU's own equal share reaches the install step without the first GPU's), and a host CUDA question
    without the notice that NVIDIA does not officially support host CUDA on a vGPU card."""
    s = Session(HOST, "ada-two")
    try:
        s.expect("Recommended plan")
        s.expect("2) Customize the plan")
        s.send("2")
        s.expect("Customize. Press Enter on any question to keep the value in brackets.")
        s.expect("Which GPUs should serve VMs?")
        s.send("")
        s.expect("Use the same settings for every GPU? [Y/n]")
        s.send("n")
        s.expect("GPU 0000:04:00.0")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.expect("Each VF is one virtual GPU for one VM. This GPU supports 1 to 4.")
        s.send("3")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("1518")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.expect("equal-share  every running VM gets the same share; no frame-rate cap, as NVIDIA does")
        s.send("")
        s.expect("Frame-rate cap for VMs on this GPU? [default]")
        s.send("")
        s.expect("GPU 0000:05:00.0")
        s.send("")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.send("equal-share")
        # Equal share has no frame-rate cap: setup asks the cap only under best effort.
        s.expect("Build NVIDIA's CUDA support for the host too? [y/N]")
        s.expect("NVIDIA does not officially support host CUDA on a vGPU card.")
        check("Frame-rate cap" not in s.text.split("GPU 0000:05:00.0")[1], "the cap was asked under equal share", s)
        s.send("")
        s.expect("Put the guest tools ISO on this host? [Y/n]")
        s.send("n")
        s.expect("Show advanced settings? [y/N]")
        s.send("")
        s.expect("Your plan")
        s.expect("VFs per GPU      3 ")
        s.expect("0000:04:00.0: up to 3 VMs share this GPU")
        # The fitted default count at setup: no driver is bound, so the card's memory is not known and the plan says what the first boot makes.
        s.expect("0000:05:00.0: 4 on the first boot: this GPU's memory is known once NVIDIA's vGPU host driver runs on it")
        s.expect("vGPU type        type 1518")
        s.expect("0000:04:00.0: what vm attach gives each VM")
        s.expect("Guest tools      off")
        s.expect("vGPU type list   filtered")
        s.expect("\n> ")
        s.send("1")
        s.expect("Done. Every selected VF is ready.")
        s.expect("sudo geforce-sriov setup --no-prompt")
        s.expect("Next: stop a VM, then run: sudo geforce-sriov vm attach VM")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        log = s.log()
        for want in ("--vfs 0000:04:00.0=3", "--type 0000:04:00.0=1518", "--guest-tools=off",
                     "--scheduler 0000:05:00.0=equal-share"):
            check(want in log, "the install step lacks %s: %s" % (want, log), s)
        check("--scheduler 0000:04:00.0" not in log and "--scheduler equal-share" not in log, "the first GPU got a scheduler: " + log, s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        for want in ("--vfs 0000:04:00.0=3", "--type 0000:04:00.0=1518", "--guest-tools=off",
                     "--scheduler 0000:05:00.0=equal-share"):
            check(want in again, "the repeat command lacks %s: %s" % (want, again), s)
        check("0000:05:00.0=4" not in again and "--type 0000:05:00.0" not in again, "the other GPU's defaults reach the repeat command: " + again, s)
    finally:
        s.cleanup()


def case_customize_same():
    """Detects (C5): with two GPUs of one model, Enter on "the same settings" that still asks the card questions twice, or answers
    that reach only the first GPU."""
    s = Session(HOST, "ada-two")
    try:
        s.expect("2) Customize the plan")
        s.send("2")
        s.expect("Which GPUs should serve VMs?")
        s.send("")
        s.expect("Use the same settings for every GPU? [Y/n]")
        s.send("")
        s.expect("Every selected GPU")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("3")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.send("")
        s.expect("Frame-rate cap for VMs on this GPU? [default]")
        s.send("off")
        s.expect("Build NVIDIA's CUDA support for the host too? [y/N]")
        s.send("")
        s.expect("Put the guest tools ISO on this host? [Y/n]")
        s.send("")
        s.expect("Show advanced settings? [y/N]")
        s.send("")
        s.expect("Your plan")
        s.expect("0000:04:00.0: up to 3 VMs share this GPU")
        s.expect("0000:05:00.0: up to 3 VMs share this GPU")
        s.expect("\n> ")
        s.send("1")
        s.expect("To repeat this setup without questions, run:\n  sudo ")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check(s.text.count("How many VMs should share this GPU") == 1, "the VF count was asked more than once", s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        for want in ("--vfs 0000:04:00.0=3", "--vfs 0000:05:00.0=3", "--frame-rate-cap 0000:04:00.0=off", "--frame-rate-cap 0000:05:00.0=off"):
            check(install and want in install[0], "the install step lacks %s: %r" % (want, install), s)
    finally:
        s.cleanup()


def case_advanced_defaults():
    """Detects: the advanced page asking more than the PCIe switches, and an ARI answer lost from the repeat command (test_uniform cli_fixes checks setup accepts it)."""
    s = Session(HOST, "ada-two")
    try:
        s.expect("2) Customize the plan")
        s.send("2")
        s.expect("Which GPUs should serve VMs?")
        s.send("")
        s.expect("Use the same settings for every GPU? [Y/n]")
        s.send("")
        s.expect("Every selected GPU")
        s.send("")
        s.send("")
        s.send("")
        s.send("")
        s.expect("Build NVIDIA's CUDA support for the host too? [y/N]")
        s.send("")
        s.expect("Put the guest tools ISO on this host? [Y/n]")
        s.send("")
        s.expect("Show advanced settings? [y/N]")
        s.send("y")
        s.expect("Keep ARI on? [Y/n]")
        s.send("n")
        s.expect("Keep MSI-X on? [Y/n]")
        s.send("")
        s.expect("Your plan")
        s.expect("\n> ")
        s.send("1")
        s.expect("To repeat this setup without questions, run:\n  sudo ")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check("kernel tree" not in s.text, "the advanced page still asks for a kernel tree: " + s.text, s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--ari=off" in again, "the repeat command lacks --ari=off: " + again, s)
    finally:
        s.cleanup()


def case_ampere_blackwell():
    """Detects: a Blackwell card left out beside an Ampere card, or a plan that asks which card to take (one driver serves both)."""
    s = Session(HOST, "ampere-blackwell")
    try:
        s.expect("GeForce RTX 3080 (Ampere)")
        s.expect("GeForce RTX 5060 Ti (Blackwell)")
        s.expect("Recommended plan")
        s.expect("1) Proceed with this plan (default, just press Enter)")
        s.send("")
        s.expect("Next: stop a VM, then run: sudo geforce-sriov vm attach VM")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check("Left out" not in s.text, "a card was left out: " + s.text, s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--device 0000:03:00.0" in again and "--device 0000:05:00.0" in again, "the repeat command selects both cards: " + again, s)
    finally:
        s.cleanup()


def case_wrong_answers_cancel():
    """Detects: a wrong answer taken as a choice, or a cancel that runs a step."""
    s = Session(HOST, "ada")
    try:
        s.expect("3) Cancel, change nothing")
        s.send("9")
        s.expect("  answer 1, 2 or 3")
        s.send("text")
        s.expect("  answer 1, 2 or 3")
        s.send("3")
        s.expect("Nothing changed.")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check(s.log() == "", "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_end_of_input():
    """Detects: end of input at the plan question that changes something or exits 0."""
    s = Session(HOST, "ada")
    try:
        s.expect("\n> ")
        s.send_eof()
        s.expect("end of input. Nothing changed.")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check(s.log() == "", "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_installed_keep():
    """Detects: a re-run that asks for anything beyond one answer when nothing changes."""
    s = Session(HOST, "installed-ada")
    try:
        s.expect("This host is set up (geforce-sriov 0.5.1). Current settings")
        s.expect("1) Keep these settings and check that every VF is ready (default, just press Enter)")
        s.send("")
        s.expect("== Checking the VFs")
        s.expect("Next: stop a VM, then run: sudo geforce-sriov vm attach VM")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check(s.since_start_until("== Checking the VFs").count("\n> ") == 1, "more than one question before the check", s)
        steps = [line.split()[2] for line in s.log().splitlines() if line.startswith("R ")]
        check(steps == ["check"], "Keep runs only the check; steps: %r" % steps, s)
    finally:
        s.cleanup()


def case_installed_change():
    """Detects: a change on an installed host that does not name its cost, or passes more than the change to the steps."""
    s = Session(HOST, "installed-ada")
    try:
        s.expect("2) Change settings")
        s.send("2")
        s.expect("GPU 0000:04:00.0")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("2")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [")
        s.send("")
        s.expect("Frame-rate cap for VMs on this GPU? [default]")
        s.send("")
        s.expect("Build NVIDIA's CUDA support for the host too? [y/N]")
        s.send("")
        s.expect("Put the guest tools ISO on this host? [Y/n]")
        s.send("")
        s.expect("Show advanced settings? [y/N]")
        s.send("")
        s.expect("This change needs:")
        s.expect("VF count of 0000:04:00.0 (4 to 2): a reboot")
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        s.expect("then run: sudo geforce-sriov vm attach VM")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        log = s.log()
        install = [line for line in log.splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--vfs 0000:04:00.0=2" in install[0] and "--type" not in install[0],
              "the install step: %r" % install, s)
    finally:
        s.cleanup()


def case_other_version():
    """Detects: setup that changes a host another version installed, or that does not name that version's uninstall."""
    s = Session(HOST, "other-version")
    try:
        s.expect("refused, nothing changed: another version of geforce-sriov")
        s.expect("sudo geforce-sriov uninstall")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check("\n> " not in s.text and "Create a compatibility report" not in s.text, "a question was asked: " + s.text, s)
        check(s.log() == "", "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_broken_config_refused():
    """Detects: a config the parser refuses replaced by defaults, on a host set up by this version, or refused without the line
    and the fix."""
    s = Session(HOST, "installed-broken")
    try:
        s.expect("setup: ")
        s.expect("line 2: unknown key 'bogus'")
        s.expect("Nothing changed. Fix the config file, then run: sudo geforce-sriov setup")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check("\n> " not in s.text, "a question was asked about a config that cannot be read", s)
        check(s.log() == "", "a step ran: %s" % s.log(), s)
    finally:
        s.cleanup()


def case_installed_change_enter_keeps():
    """Detects: a Change settings question whose default is not the current setting, so that Enter changes it; every setting is
    away from its fresh default here, and Enter on every question must leave nothing to install."""
    s = Session(HOST, "installed-settings")
    try:
        s.expect("2) Change settings")
        s.send("2")
        s.expect("How many VMs should share this GPU (VFs)? [2]")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [")
        s.send("")
        s.expect("Frame-rate cap for VMs on this GPU? [off]")
        s.send("")
        s.expect("Build NVIDIA's CUDA support for the host too? [Y/n]")
        s.expect("NVIDIA does not officially support host CUDA on a vGPU card.")
        s.send("")
        s.expect("Put the guest tools ISO on this host? [y/N]")
        s.send("")
        s.expect("Show advanced settings? [y/N]")
        s.send("")
        s.expect("Your plan")
        s.expect("Note             NVIDIA does not officially support host CUDA on a vGPU card.")
        s.expect("\n> ")
        s.send("")
        s.expect("Every selected VF is ready. Nothing to bring up.")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check("This change needs:" not in s.text, "Enter on every question changed a setting: " + s.text, s)
        steps = [line.split()[2] for line in s.log().splitlines() if line.startswith("R ")]
        check(steps == ["check"], "Enter on every question runs only the check; steps: %r" % steps, s)
    finally:
        s.cleanup()


def case_installed_other_build():
    """Detects (there is no in-place upgrade): setup run from another build of this version that installs nothing, or does not say so in the plan; and
    a run from the installed build that installs again."""
    s = Session(HOST, "installed-build")
    try:
        s.expect("This package is another build of geforce-sriov 0.5.1 than the installed one (/usr/local/bin/geforce-sriov differs).")
        s.expect("Setup installs this build.")
        s.expect("1) Keep these settings, install this build and check that every VF is ready (default, just press Enter)")
        s.send("")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install, "no install step: " + s.log(), s)
    finally:
        s.cleanup()
    s = Session(HOST, "installed-same-build")
    try:
        s.expect("1) Keep these settings and check that every VF is ready (default, just press Enter)")
        s.send("")
        s.expect("== Checking the VFs")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check("another build" not in s.text, "the installed build is called another one: " + s.text, s)
        steps = [line.split()[2] for line in s.log().splitlines() if line.startswith("R ")]
        check(steps == ["check"], "the installed build runs only the check; steps: %r" % steps, s)
    finally:
        s.cleanup()


TWO_VMS = ["--vm", "198:0000:04:00.4:1", "--vm", "203:0000:04:00.5:0", "--vm", "206:0000:05:00.4:0"]


def case_card_count_with_vm_running():
    """Detects: the card page that lists no VMs, a VF count refused because a VM runs (it only writes settings), a type question offered
    while a VM runs on the card, or a change that passes more than the one card's count to the install step."""
    s = Session(HOST, "installed-two", TWO_VMS)
    try:
        s.expect("This host is set up")
        s.expect("Your GPUs")
        s.expect("      VF 0000:04:00.4  VM 198 (running)")
        s.expect("      VF 0000:04:00.5  VM 203 (stopped)")
        s.expect("      VF 0000:05:00.4  VM 206 (stopped)")
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("Which GPU?")
        s.send("1")
        s.expect("GPU 0000:04:00.0")
        s.expect("Used by: VM 198 (running) on VF 0000:04:00.4")
        s.expect("A VM is running on this GPU: 198 (VF 0000:04:00.4)")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("3")
        s.expect("This change needs:")
        s.expect("VF count of 0000:04:00.0 (4 to 3)")
        s.expect("VMs that use 0000:04:00.0: 198 (running, VF 0000:04:00.4), 203 (stopped, VF 0000:04:00.5)")
        check("0000:05:00.0:" not in s.text[s.text.index("This change needs:"):], "the plan names the other card's VMs", s)
        check("How much video memory should each VM get" not in s.text, "a type question while a VM runs on the GPU", s)
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--vfs 0000:04:00.0=3" in install[0] and "--type" not in install[0] and "0000:05:00.0" not in install[0],
              "the install step: %r" % install, s)
    finally:
        s.cleanup()


def case_card_no_change_with_vm_running():
    """Detects: a type change offered, or applied, with a VM running on the card; nothing may run when the card is left as it is."""
    s = Session(HOST, "installed-two", TWO_VMS)
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("Which GPU?")
        s.send("1")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("")
        s.expect("\n> ")
        check("How much video memory should each VM get" not in s.text, "a type question while a VM runs on the GPU", s)
        s.send("3")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_card_type_other_card():
    """Detects: a VM on one card that blocks a type change of the other card, or a type that never reaches the install step."""
    s = Session(HOST, "installed-two", TWO_VMS)
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("Which GPU?")
        s.send("2")
        s.expect("GPU 0000:05:00.0")
        s.expect("Used by: VM 206 (stopped) on VF 0000:05:00.4")
        check("A VM is running on this GPU" not in s.text, "a running VM named on a GPU that has none", s)
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("941")
        s.expect("Give each VF its own vGPU type? [y/N]")
        s.send("")
        s.expect("vGPU type of 0000:05:00.0")
        s.expect("VMs that use 0000:05:00.0: 206 (stopped, VF 0000:05:00.4)")
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--type 0000:05:00.0=941" in install[0] and "--vfs" not in install[0], "the install step: %r" % install, s)
    finally:
        s.cleanup()


def case_set_type_refused_with_vm():
    """Detects: a type change that goes through with a VM running on the card (no prompt), or one that names the wrong VMs, or writes anything."""
    s = Session(HOST, "installed-two", TWO_VMS + ["--no-prompt", "--type", "0000:04:00.0=941"])
    try:
        s.expect("Cannot change the vGPU type of 0000:04:00.0 now: these VMs are running on it: 198 (VF 0000:04:00.4).")
        s.expect("Nothing changed. Stop them, then run: sudo geforce-sriov setup")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_set_type_other_card_and_count_accepted():
    """Detects: a VM of another card that blocks a type change, and a VF-count change that is refused for a running VM."""
    for flag, want in (("--type", "--type 0000:05:00.0=941"), ("--vfs", "--vfs 0000:04:00.0=3")):
        value = "0000:05:00.0=941" if flag == "--type" else "0000:04:00.0=3"
        s = Session(HOST, "installed-two", TWO_VMS + ["--no-prompt", flag, value])
        try:
            check(s.finish() == 0, "%s: exit status %r" % (flag, s.status), s)
            install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
            check(install and want in install[0], "%s: the install step: %r" % (flag, install), s)
        finally:
            s.cleanup()


def case_device_flag_keeps_other_card():
    """Detects: `setup --device X` on a host with two selected cards that drops the other card from the selection, and with it its settings."""
    s = Session(HOST, "installed-two", ["--no-prompt", "--device", "0000:05:00.0", "--vfs", "0000:05:00.0=3"])
    try:
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--vfs 0000:05:00.0=3" in install[0] and
              ("--device" not in install[0] or ("--device 0000:04:00.0" in install[0] and "--device 0000:05:00.0" in install[0])),
              "the install step keeps both cards selected and changes the count: %r" % install, s)
        check("This change needs:" in s.text and "VF count of 0000:05:00.0 (4 to 3)" in s.text and "reboot" in s.text.split("VF count of 0000:05:00.0")[1].split("\n")[0],
              "a VF-count change given as a flag does not name what applying it takes", s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--device 0000:04:00.0" in again and "--device 0000:05:00.0" in again, "the repeat command selects both cards: " + again, s)
    finally:
        s.cleanup()


def case_device_flag_keeps_bdfs_order():
    """Detects: `setup --device X` naming the second of two selected cards that moves it first, so the install step rewrites bdfs in
    another order and a pure reorder reads as a settings change."""
    s = Pipe(HOST, "installed-two", ["--no-prompt", "--device", "0000:05:00.0", "--vfs", "0000:05:00.0=3"])
    try:
        check(s.status == 0, "exit status %r" % s.status, s)
        steps = [line for line in s.log().splitlines() if " install " in line]
        check(steps and all("--device" not in line or "--device 0000:04:00.0 --device 0000:05:00.0" in line for line in steps),
              "an install step names the cards out of the config's order: %r" % steps, s)
        check("the selection" not in s.text, "the same cards read as a selection change", s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--device 0000:04:00.0 --device 0000:05:00.0" in again, "the repeat command reorders the cards: " + again, s)
    finally:
        s.cleanup()


def case_no_terminal_shows_plan_only():
    """Detects: setup without a terminal and without --no-prompt that applies the plan (a step runs or the config changes)
    instead of showing it and exiting 3, on a first install and on a change of an installed host."""
    for fixture, args, plan in (("ada", [], "Recommended plan"), ("installed-two", ["--vfs", "0000:05:00.0=3"], "This change needs:")):
        s = Pipe(HOST, fixture, args)
        try:
            config = s.read("config")
            check(s.status == 3, "[%s] exit status %r" % (fixture, s.status), s)
            check(plan in s.text and "Nothing changed. Run setup on a terminal, or add --no-prompt to apply." in s.text,
                  "[%s] the plan or the stop message is missing" % fixture, s)
            check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "[%s] a step ran: %s" % (fixture, s.log()), s)
            check(config == (None if fixture == "ada" else "bdfs=0000:04:00.0,0000:05:00.0\n"), "[%s] the config changed: %r" % (fixture, config), s)
        finally:
            s.cleanup()


def case_no_terminal_no_prompt_applies():
    """Detects: --no-prompt without a terminal that stops at the plan instead of applying it, as the plan-only run does."""
    for fixture, args in (("ada", []), ("installed-two", ["--vfs", "0000:05:00.0=3"])):
        s = Pipe(HOST, fixture, ["--no-prompt"] + args)
        try:
            check(s.status == 0, "[%s] exit status %r" % (fixture, s.status), s)
            check("add --no-prompt to apply" not in s.text, "[%s] stopped at the plan" % fixture, s)
            check([line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line],
                  "[%s] no install step ran: %s" % (fixture, s.log()), s)
        finally:
            s.cleanup()


def case_card_mixed_sizes():
    """Detects: a Blackwell card page that does not offer a type for each VF (mixed sizes are on with the entry-acceptance row,
    which every build carries, D160), or per-VF types that do not reach the install step as a per-VF list."""
    s = Session(HOST, "installed-blackwell")
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("GPU 0000:05:00.0")
        s.expect("How many VMs should share this GPU (VFs)? [")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("1518")
        s.expect("Give each VF its own vGPU type? [y/N]")
        check("To give each VF its own size" not in s.text, "the type question on the card page pointed to the card page", s)
        s.send("y")
        s.expect("Type of each VF? [1518,1518,1518,1518]")
        s.send("1518,1518,1519,1519")
        s.expect("vGPU type of 0000:05:00.0")
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--vf-types 0000:05:00.0=1518,1518,1519,1519" in install[0], "the install step: %r" % install, s)
    finally:
        s.cleanup()

def case_card_type_follows_count():
    """Detects: after a VF count is chosen on the card page, the type question listing or accepting a type that holds fewer
    VFs than that count (the plan refuses it, so the answers were lost at the end), or a default type that does not follow the count
    (D167: with 3 VFs the largest type that lets all 3 run is 1521)."""
    s = Session(HOST, "installed-blackwell-table")
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("GPU 0000:05:00.0")
        s.expect("How many VMs should share this GPU (VFs)? [4]")
        s.send("3")
        s.expect("How much video memory should each VM get (vGPU type)? [1521]")
        s.expect("Sizes this GPU fits for 3 VFs: type 1518 (2 GiB), type 1519 (3 GiB), type 1521 (4 GiB).")
        s.send("1523")
        s.expect("type 1523 does not fit that many VFs on this GPU.")
        s.expect("How much video memory should each VM get (vGPU type)? [1521]")
        s.send("1519")
        s.expect("Give each VF its own vGPU type? [y/N]")
        s.send("")
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        check("6 GiB" not in s.text.split("for 3 VFs:")[1].split("\n")[0], "the list for 3 VFs names a type that holds 2", s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--vfs 0000:05:00.0=3" in install[0] and "--type 0000:05:00.0=1519" in install[0] and "1523" not in install[0],
              "the install step: %r" % install, s)
    finally:
        s.cleanup()

def case_unknown_vms_refuse_type_change():
    """Detects: a type change that goes through while it is unknown which VMs use the card (an unreadable VM tree read as no VM), or a VF count
    refused for the same reason (it only writes settings)."""
    if os.geteuid() == 0:
        return
    s = Session(HOST, "installed-two", ["--vm-unreadable", "--no-prompt", "--type", "0000:04:00.0=941"])
    try:
        s.expect("Cannot change the vGPU type of 0000:04:00.0 now: which VMs use it is unknown (cannot read ")
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "a step ran: " + s.log(), s)
    finally:
        s.cleanup()
    s = Session(HOST, "installed-two", ["--vm-unreadable", "--no-prompt", "--vfs", "0000:04:00.0=3"])
    try:
        check(s.finish() == 0, "a VF count was refused: exit status %r" % s.status, s)
    finally:
        s.cleanup()

def case_type_list_unread_on_installed_host():
    """Detects (BENCH-ADA finding 1): on a host that is set up and booted (NVIDIA's driver runs on the GPU) whose list of sizes could
    not be read, a type question that says the list appears after the first boot; it names the failed read instead."""
    s = Session(HOST, "installed-blackwell")
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("GPU 0000:05:00.0")
        s.expect("How many VMs should share this GPU (VFs)?")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.expect("This GPU's list of sizes cannot be read now: NVIDIA's driver runs on it, and nvidia-smi")
        s.expect("`nvidia-smi -i 0000:05:00.0 --query-gpu=memory.total --format=csv` shows why")
        check("appears after the" not in s.text, "the list said to appear after a boot on a booted host", s)
        s.send_eof()
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "a step ran: " + s.log(), s)
    finally:
        s.cleanup()

def case_no_prompt_plan_names_type_and_scheduler():
    """Detects (boot 2): a --no-prompt first install whose output names neither each GPU's vGPU type nor its scheduler before the
    first step, so only the repeat command at the end shows them."""
    s = Pipe(HOST, "ada-two", ["--no-prompt", "--device", "0000:04:00.0", "--device", "0000:05:00.0", "--type", "0000:04:00.0=1518",
                               "--scheduler", "0000:05:00.0=equal-share"])
    try:
        check(s.status == 0, "exit status %r" % s.status, s)
        plan = s.text.split("== Checking this host")[0]
        for want in ("Your plan", "vGPU type        type 1518", "0000:04:00.0: what vm attach gives each VM",
                     "vGPU scheduler   best effort      0000:04:00.0: NVIDIA's default: a busy VM may use time the others leave",
                     "vGPU scheduler   equal share      0000:05:00.0: every running VM gets the same share; no frame-rate cap"):
            check(want in plan, "the plan before the first step lacks %r" % want, s)
    finally:
        s.cleanup()


def case_plan_names_default_type():
    """Detects (D167): a plan that shows a GPU's default type without saying it is the default for its VF count."""
    s = Pipe(HOST, "installed-blackwell-table", ["--vfs", "0000:05:00.0=3"])
    try:
        check(s.status == 3, "exit status %r" % s.status, s)
        check("vGPU type        type 1521 (4 GiB) the default type for 3 VFs; what vm attach gives each VM" in s.text,
              "the plan does not name the default type", s)
    finally:
        s.cleanup()


def case_card_type_back_to_default():
    """Detects: a type question that does not take default on a GPU whose type a key chose, or a default answer that does not
    reach the install step as --type ADDRESS=default (the key then stays)."""
    s = Session(HOST, "installed-blackwell-typed")
    try:
        s.expect("3) Change the VFs and vGPU types of one card")
        s.send("3")
        s.expect("GPU 0000:05:00.0")
        s.expect("How many VMs should share this GPU (VFs)? [")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)? [1519]")
        s.expect("Answer default for the default type: the largest that lets every VF run at once.")
        s.send("default")
        s.expect("Give each VF its own vGPU type? [y/N]")
        s.send("")
        s.expect("\n> ")
        s.send("1")
        s.expect("== Installing")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        install = [line for line in s.log().splitlines() if " install " in line and "--dry-run" not in line]
        check(install and "--type 0000:05:00.0=default" in install[0], "the install step: %r" % install, s)
    finally:
        s.cleanup()


def case_share_refused_beside_host_display():
    """Detects (D177): equal share taken on the GPU that shows the host display (the display server then gets no GPU time), or a
    refusal that does not name both ways out and ask again."""
    s = Session(HOST, "ada-boot", ["--display=boot-gpu"])
    try:
        s.expect("2) Customize the plan")
        s.send("2")
        s.expect("How many VMs should share this GPU (VFs)? [")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.send("equal-share")
        s.expect("0000:04:00.0 shows the host display (console or desktop), and equal share on the same GPU")
        s.expect("Choose best effort for this GPU (--scheduler 0000:04:00.0=best-effort), or turn the host display off "
                 "(--display=off). Nothing changed.")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.send_eof()
        check(s.finish() == 3, "exit status %r" % s.status, s)
        check([line for line in s.log().splitlines() if line.startswith("R ")] == [], "a step ran: " + s.log(), s)
    finally:
        s.cleanup()


def case_console_off_turns_desktop_off():
    """Detects (D179): Customize turning the host console off while the host desktop stays on, a plan that then refuses the
    desktop without its console, or a desktop question asked for a console that is off."""
    s = Session(HOST, "ada-boot", ["--display=boot-gpu", "--host-desktop=on"])
    try:
        s.expect("2) Customize the plan")
        s.send("2")
        s.expect("How many VMs should share this GPU (VFs)? [")
        s.send("")
        s.expect("How much video memory should each VM get (vGPU type)?")
        s.send("")
        s.expect("vGPU scheduler for this GPU? [best-effort]")
        s.send("")
        s.expect("Frame-rate cap for VMs on this GPU? [default]")
        s.send("")
        s.expect("Show the host console on this GPU's monitor? [Y/n]")
        s.send("n")
        s.expect("Build NVIDIA's CUDA support for the host too? [y/N]")
        check("Draw the host desktop" not in s.text, "the desktop was asked with the console off", s)
        s.send("")
        s.expect("Put the guest tools ISO on this host? [Y/n]")
        s.send("")
        s.expect("Show advanced settings? [y/N]")
        s.send("")
        s.expect("Your plan")
        s.expect("\n> ")
        check("needs --display=boot-gpu" not in s.text, "the plan refused the desktop: " + s.text, s)
        s.send("1")
        s.expect("To repeat this setup without questions, run:\n  sudo ")
        check(s.finish() == 0, "exit status %r" % s.status, s)
        again = s.text.split("To repeat this setup without questions, run:\n  sudo ")[1].split("\n")[0]
        check("--host-desktop=on" not in again and "--display=boot-gpu" not in again, "the repeat command keeps the console or desktop: " + again, s)
    finally:
        s.cleanup()


CASES = [v for k, v in sorted(globals().items()) if k.startswith("case_")]


def main():
    failed = 0
    for case in CASES:
        try:
            case()
            print("ok   %s" % case.__name__)
        except Failure as e:
            failed += 1
            print("FAIL %s: %s" % (case.__name__, e))
        except Exception:
            failed += 1
            print("FAIL %s:\n%s" % (case.__name__, traceback.format_exc()))
    print("test_setup_tty: %d sessions, %d failures" % (len(CASES), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
