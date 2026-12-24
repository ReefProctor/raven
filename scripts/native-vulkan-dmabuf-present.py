#!/usr/bin/env python3
"""Run a direct Wayland dma-buf presentation check in isolated headless labwc.

Selects a hardware DRM render node with timeline syncobj support and a matching
Vulkan ICD, starts headless labwc on that render node, and runs the Windows
fixture with RAVEN_DMABUF=1. Exits 77 (CTest SKIP_RETURN_CODE) when no hardware
DRM render node or matching Vulkan ICD is available, or when lavapipe is forced.

usage: native-vulkan-dmabuf-present.py RAVEN CLIENT WORKDIR MODE
"""

from pathlib import Path
import fcntl
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

DRM_IOCTL_GET_CAP = 0xC010640C
DRM_CAP_SYNCOBJ_TIMELINE = 0x14

VENDOR_ICDS = [
    ("0x8086", ["/usr/share/vulkan/icd.d/intel_icd.x86_64.json"]),
    ("0x1002", ["/usr/share/vulkan/icd.d/radeon_icd.x86_64.json", "/usr/share/vulkan/icd.d/amd_icd64.json"]),
    ("0x10de", ["/usr/share/vulkan/icd.d/nvidia_icd.json"]),
]


def has_timeline_syncobj(render_node: Path) -> bool:
    try:
        fd = os.open(render_node, os.O_RDWR | os.O_CLOEXEC)
    except OSError:
        return False
    try:
        buf = bytearray(struct.pack("QQ", DRM_CAP_SYNCOBJ_TIMELINE, 0))
        fcntl.ioctl(fd, DRM_IOCTL_GET_CAP, buf)
        _, value = struct.unpack("QQ", buf)
        return value != 0
    except OSError:
        return False
    finally:
        os.close(fd)


def find_device_and_icd():
    forced_icd = os.environ.get("VK_DRIVER_FILES", "")
    if "lvp_icd" in forced_icd:
        return None, None
    nodes = []
    for node in sorted(Path("/dev/dri").glob("renderD*")):
        if not has_timeline_syncobj(node):
            continue
        vendor_path = Path("/sys/class/drm") / node.name / "device" / "vendor"
        vendor = vendor_path.read_text().strip().lower() if vendor_path.exists() else ""
        nodes.append((node, vendor))
    if not nodes:
        return None, None
    if forced_icd:
        lower = forced_icd.lower()
        want = "0x8086" if "intel" in lower else ("0x1002" if ("radeon" in lower or "amd" in lower) else ("0x10de" if "nvidia" in lower else ""))
        for node, vendor in nodes:
            if not want or vendor == want:
                return node, forced_icd
        return None, None
    for want_vendor, icds in VENDOR_ICDS:
        icd = next((p for p in icds if Path(p).exists()), None)
        if not icd:
            continue
        for node, vendor in nodes:
            if vendor == want_vendor:
                return node, icd
    return None, None


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    raven, client, work = (Path(argument).resolve() for argument in sys.argv[1:4])
    mode = sys.argv[4]
    render_node, icd = find_device_and_icd()
    if not render_node or not icd:
        print("skipping: no hardware DRM timeline render node with matching Vulkan ICD", file=sys.stderr)
        sys.exit(77)

    work.mkdir(parents=True, exist_ok=True)
    runtime = Path(tempfile.mkdtemp(prefix=f"wl-{mode}-", dir=os.environ.get("TMPDIR", str(work))))
    env = os.environ | {
        "XDG_RUNTIME_DIR": str(runtime),
        "WAYLAND_DISPLAY": "wayland-0",
        "WLR_BACKENDS": "headless",
        "WLR_RENDERER": "gles2",
        "WLR_HEADLESS_OUTPUTS": "1",
        "WLR_RENDER_DRM_DEVICE": str(render_node),
        "VK_DRIVER_FILES": icd,
        "RAVEN_VULKAN_INPROCESS": "1",
        "RAVEN_PARALLEL": "1",
        "RAVEN_DMABUF": "1",
        "RAVEN_TRACE_PRESENT": "1",
        "RAVEN_PREFIX": str(work / "prefix"),
    }
    compositor = None
    try:
        with (work / "compositor.log").open("wb") as log:
            compositor = subprocess.Popen(["labwc"], env=env, stdout=log, stderr=log)
            deadline = time.monotonic() + 10
            while not (runtime / "wayland-0").exists():
                if compositor.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("isolated compositor did not start")
                time.sleep(0.05)
            result = subprocess.run(
                [str(raven), "--run-process", "--execution=native", "--timeout-ms=10000", "--desktop=wayland",
                 str(client), "--", mode],
                env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=20)
        output = result.stdout + result.stderr
        if result.returncode or "Native entry returned 0 " not in output or "present: dmabuf swap chain " not in output:
            raise RuntimeError(f"dmabuf {mode} test failed with status {result.returncode}: {output}")
        print(f"Direct Wayland dma-buf {mode} check passed on {render_node}")
    finally:
        if compositor is not None and compositor.poll() is None:
            compositor.kill()
            compositor.wait(timeout=10)
        shutil.rmtree(runtime, ignore_errors=True)


if __name__ == "__main__":
    main()
