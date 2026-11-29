# Performance

This page compares a VM with the host on a Blackwell card. It also shows how the host and the VMs share a card.

Most of the changes act at boot, when the VFs are created or when a VM starts. None of them adds code to the path that runs the GPU's work.

## Blackwell: a VM compared with the host

The same benchmarks ran twice on one RTX 5060 Ti 16 GB:

- Host: the whole card, with 16 GB. The programs ran in a container on the Proxmox VE host that sees only this card. They drew to the host's X screen on the card's HDMI output. The video encoding test ran on the host itself, outside the container.
- VM: one Debian 12 VM on an 8 GB vGPU of type RTX PRO 6000 Blackwell DC-8Q. It drew to a 1920 × 1080 X screen on the vGPU, with XFCE and no streaming client. The guest was licensed.

The card had two VFs of this type. The VM on the second VF was shut down during the tests, so the tested VM had the GPU's time to itself.

Both sides shared this setup:

- A Proxmox VE host with two Xeon E5-2696 v4 CPUs. Each side had 8 CPU cores and 16 GB of RAM. The VM used the host CPU type (`cpu: host`).
- NVIDIA's vGPU host driver 580.159.01 with geforce-sriov 0.5.0, and NVIDIA's Linux guest driver 580.159.03 in the VM.
- The host programs used the 580.159.03 libraries that geforce-sriov installs for host CUDA and graphics. Blender's OptiX device also needs NVIDIA's OptiX files (`libnvoptix`, `libnvidia-rtcore`, `nvoptix.bin`), which host CUDA installs from the same 580.159.03 driver.
- Vsync off in every test: `__GL_SYNC_TO_VBLANK=0` for OpenGL, and each benchmark's own vsync option.
- Each test ran 3 times, and the table shows the median. The graphics tests with the 60 FPS cap on ran once.

The tools:

| Tool | Version | Test |
|---|---|---|
| Blender Benchmark CLI | Launcher 3.3.0, Blender 4.5.0 | Scenes monster, junkshop and classroom, on the OptiX and CUDA devices |
| llama.cpp `llama-bench` | Build b12810, CUDA 12.9 | Meta-Llama-3.1-8B-Instruct Q4_K_M with every layer on the GPU. Prompt of 512 tokens (pp512) and 128 generated tokens (tg128), 5 repetitions |
| FFmpeg | 6.1.6, static build | NVDEC decode into NVENC encode of a 1080p H.264 clip of 5766 frames, preset p4 at 8 Mbit/s |
| Unigine Superposition | 1.1 | OpenGL, 1920 × 1080 full screen. 1080p Medium: shaders and textures quality 1, depth of field and motion blur on. 1080p Extreme: shaders quality 3, textures quality 2 |
| GravityMark | 1.89 | Vulkan, 1920 × 1080 window, 200,000 asteroids. A second run with ray tracing on |

The commands, the same on both sides:

```sh
benchmark-launcher-cli benchmark --blender-version 4.5.0 --device-type OPTIX --json monster junkshop classroom
benchmark-launcher-cli benchmark --blender-version 4.5.0 --device-type CUDA --json monster junkshop classroom
llama-bench -m Meta-Llama-3.1-8B-Instruct-Q4_K_M.gguf -ngl 99 -p 512 -n 128 -r 5
ffmpeg -hwaccel cuda -hwaccel_output_format cuda -i clip.mp4 -an -c:v h264_nvenc -preset p4 -b:v 8M -f null -
ffmpeg -hwaccel cuda -hwaccel_output_format cuda -i clip.mp4 -an -c:v hevc_nvenc -preset p4 -b:v 8M -f null -
superposition -mode 2 -preset 0 -video_app opengl -video_width 1920 -video_height 1080 -video_fullscreen 1 -video_vsync 0 -shaders_quality 1 -textures_quality 1 -dof 1 -motion_blur 1
GravityMark.x64 -vk -width 1920 -height 1080 -fullscreen 0 -vsync 0 -temporal 1 -benchmark 1 -close 1
```

`superposition` is the engine binary in Superposition's `bin` folder. For 1080p Extreme, use `-shaders_quality 3 -textures_quality 2`. For the ray tracing run, add `-raytracing 1` to GravityMark.

Higher is better in every row:

| Test | Host | VM, 60 FPS cap (default) | VM, cap off | VM as % of host (cap on / cap off) |
|---|---|---|---|---|
| Blender OptiX monster (samples per minute) | 2095.5 | 2120.4 | - | 101 % |
| Blender OptiX junkshop | 1208.6 | 1212.4 | - | 100 % |
| Blender OptiX classroom | 1201.0 | 1202.3 | - | 100 % |
| Blender CUDA monster | 1273.6 | 1274.0 | - | 100 % |
| Blender CUDA junkshop | 636.1 | 638.9 | - | 100 % |
| Blender CUDA classroom | 580.9 | 580.1 | - | 100 % |
| llama.cpp pp512 (tokens per second) | 3744 | 3753 | - | 100 % |
| llama.cpp tg128 (tokens per second) | 85.1 | 86.2 | - | 101 % |
| FFmpeg NVDEC to NVENC H.264 (FPS) | 589 | 590 | - | 100 % |
| FFmpeg NVDEC to NVENC HEVC (FPS) | 511 | 512 | - | 100 % |
| Superposition 1080p Medium (FPS) | 170.3 | 60.0 | 130.6 | 35 % / 77 % |
| Superposition 1080p Extreme (FPS) | 60.4 | 58.4 | 60.0 | 97 % / 99 % |
| GravityMark 200,000 asteroids (FPS) | 564.4 | 136.7 | 132.9 | 24 % / 24 % |
| GravityMark with ray tracing (FPS) | 473.8 | 124.9 | 124.7 | 26 % / 26 % |

What the results show:

- Compute, AI and video encoding in the VM matched the host. Blender, llama.cpp and FFmpeg came within 1 % of the host, which is within the variation between runs.
- The 8 GB vGPU was enough for these tests. The model (4.58 GiB) and the three Blender scenes fit in it. A larger model would not fit in the VM.
- Heavy 3D matched the host. Superposition 1080p Extreme kept the GPU fully busy on both sides, and the VM reached 99 % of the host with the cap off.
- At high frame rates, graphics in the VM fell behind the host. With the cap off, Superposition 1080p Medium reached 131 FPS in the VM and 170 FPS on the host. That is about 1.8 ms more per frame in the VM. GravityMark reached about 130 FPS in the VM and 470 to 560 FPS on the host. That is about 5.7 ms more per frame. The VM ran GravityMark at the same frame rate with and without ray tracing.
- The cause is a fixed cost per frame. Each frame costs a few extra milliseconds on the virtual GPU. Light scenes that run at several hundred FPS on the host reach about 130 to 180 FPS in the VM. No setting changed this. The desktop compositor, full screen, the console display and the frame-rate cap made no difference.
- A VM can be held to 60 FPS by default. This is NVIDIA's frame-rate limiter, and geforce-sriov keeps it unless you change it. The cap held Superposition 1080p Medium, an OpenGL benchmark, at 60 FPS. GravityMark, a Vulkan benchmark run in a window, was not held: 137 FPS with the cap and 133 FPS without it.
- To turn the cap off for one GPU, stop its VMs and run `sudo geforce-sriov setup --frame-rate-cap ADDRESS=off`. See [Frame-rate cap](configuration.md#frame-rate-cap).
- These results are for one busy VM. With two busy VMs on the card, NVIDIA's default scheduler shares the GPU's time between them ([Choosing the vGPU scheduler](configuration.md#choosing-the-vgpu-scheduler)).

## The host and the VMs share one card

The host can use the card for its desktop, CUDA and Vulkan while VMs use the same card, and NVENC and NVDEC through host CUDA: H.264 and HEVC encode and decode on Ada and Blackwell, and AV1 encode and decode on Blackwell. NVIDIA does not officially support a host display, a host desktop or host CUDA on a vGPU card. A card the host uses gives all its VMs one vGPU type, and the card that shows the host display uses the best-effort scheduler. See [Host desktop](host.md#host-desktop) and [Host CUDA](host.md#host-cuda) for setup.

The screenshot shows a Proxmox VE host with an Ada and a Blackwell card selected. The RTX 5060 Ti draws the desktop, host CUDA runs on both selected GPUs, and `nvidia-smi` lists one vGPU process on each.

<a href="images/host.png"><img src="images/host.png" width="100%" alt="Proxmox VE host with the desktop drawn by an RTX 5060 Ti, fastfetch, host CUDA running on two GPUs and nvidia-smi listing two vGPU processes"></a>

The other two screenshots of the project overview are on the [Blackwell](blackwell.md#screenshots) page. They show a Debian 12 guest whose desktop is drawn by the vGPU, and a Windows 11 guest with the vGPU in Settings, GPU-Z and the NVIDIA Control Panel.
