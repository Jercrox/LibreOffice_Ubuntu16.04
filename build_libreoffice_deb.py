#!/usr/bin/env python3
"""Build a unified Ubuntu 16.04 (GLIBC 2.23)-compatible LibreOffice 26.8.4 .deb package."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

BUILD_DIR = Path("/home/empleados/libreoffice-ubuntu16-build")
DEFAULT_VERSION = "26.8.4"
DEFAULT_OUTPUT = Path(f"/home/empleados/libreoffice_{DEFAULT_VERSION}-1~ubuntu16.04_amd64.deb")

LO_DEB_TAR = Path("/tmp/lo_inspect/lo_deb.tar.gz")
LO_LANG_ES_TAR = Path("/tmp/lo_inspect/lang_es.tar.gz")
LO_DEB_URL = f"https://download.documentfoundation.org/libreoffice/stable/{DEFAULT_VERSION}/deb/x86_64/LibreOffice_{DEFAULT_VERSION}_Linux_x86-64_deb.tar.gz"
LO_LANG_ES_URL = f"https://download.documentfoundation.org/libreoffice/stable/{DEFAULT_VERSION}/deb/x86_64/LibreOffice_{DEFAULT_VERSION}_Linux_x86-64_deb_langpack_es.tar.gz"

GCC_OUT_LIB64 = Path("/tmp/lo_gcc_out/x86_64-xenial-linux-gnu/lib64")
FREETYPE_LIB = Path("/tmp/lo_freetype_build/freetype-VER-2-13-3/build/libfreetype.so.6.20.2")
COMPAT_LIB = Path("/tmp/lo_compat_out/liblibreoffice_xenial_compat.so")
XENIAL_SYSROOT = Path("/tmp/lo_xenial_sysroot")
FF_NSS_DIR = Path("/home/empleados/firefox-ubuntu16-build/firefox-src/obj-ubuntu16/dist/firefox")
NSS_LIBS = [
    "libnspr4.so",
    "libplc4.so",
    "libplds4.so",
    "libnssutil3.so",
    "libnss3.so",
    "libsmime3.so",
    "libssl3.so",
    "libsoftokn3.so",
    "libfreeblpriv3.so",
    "libmozsqlite3.so",
]

PATCHELF_CANDIDATES = [
    Path("/home/empleados/rustdesk-ubuntu16-build/patchelf"),
    Path("/home/empleados/agy-ubuntu16-build/patchelf"),
]

# Optional desktop/multimedia plugins requiring GTK4, Qt6, Qt5/KF5 unavailable on Ubuntu 16.04
REMOVE_FILES = [
    "opt/libreoffice26.8/program/libvclplug_gtk4lo.so",
    "opt/libreoffice26.8/program/libavmediagtk.so",
    "opt/libreoffice26.8/program/libvclplug_qt5lo.so",
    "opt/libreoffice26.8/program/libvclplug_qt6lo.so",
    "opt/libreoffice26.8/program/libavmediaqt6.so",
    "opt/libreoffice26.8/program/libvclplug_kf5lo.so",
    "opt/libreoffice26.8/program/libvclplug_gtk3_kde5lo.so",
    "opt/libreoffice26.8/program/libkf5be1lo.so",
    "opt/libreoffice26.8/program/lo_kde5filepicker",
    "usr/share/metainfo/org.libreoffice26.8.kde.metainfo.xml",
]

MAX_GLIBC = (2, 23)
GLIBC_VER_RE = re.compile(r"^GLIBC_(\d+)\.(\d+)(?:\.(\d+))?$")
DIVERT_CMDS = [
    ("libreoffice", "soffice"),
    ("soffice", "soffice"),
    ("lowriter", "swriter"),
    ("localc", "scalc"),
    ("loimpress", "simpress"),
    ("lodraw", "sdraw"),
    ("lobase", "sbase"),
    ("lomath", "smath"),
    ("unopkg", "unopkg"),
]


def find_patchelf() -> str:
    for cand in PATCHELF_CANDIDATES:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    which = shutil.which("patchelf")
    if which:
        return which
    raise FileNotFoundError("patchelf not found")


def parse_glibc(name: str):
    m = GLIBC_VER_RE.match(name)
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2)))


def is_elf(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def defined_syms(elf_path: Path) -> set[str]:
    out = subprocess.check_output(
        ["nm", "-D", "--defined-only", str(elf_path)],
        env={**os.environ, "LC_ALL": "C"},
        text=True,
        errors="replace",
    )
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if parts:
            syms.add(parts[-1].split("@")[0])
    return syms


def strip_future_glibc_verneed(elf_path: Path):
    """Strip libc.so.6 / libm.so.6 verneeds > 2.23, unlinking empty Verneed nodes cleanly."""
    data = bytearray(elf_path.read_bytes())
    e_shoff, = struct.unpack_from("<Q", data, 40)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)

    def sec(idx):
        return struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + idx * e_shentsize)

    shstr_off = sec(e_shstrndx)[4]
    secs = {}
    for idx in range(e_shnum):
        sh = sec(idx)
        end = data.index(0, shstr_off + sh[0])
        secs[data[shstr_off + sh[0] : end].decode("ascii", "replace")] = sh

    if ".gnu.version_r" not in secs or ".gnu.version" not in secs or ".dynstr" not in secs:
        return

    dynstr_off = secs[".dynstr"][4]

    def get_dynstr(off):
        return data[dynstr_off + off : data.index(0, dynstr_off + off)].decode("ascii", "replace")

    verneed_off, verneed_size = secs[".gnu.version_r"][4], secs[".gnu.version_r"][5]
    versym_off, versym_size = secs[".gnu.version"][4], secs[".gnu.version"][5]

    pos = verneed_off
    removed = {}
    kept_nodes = []  # list of (node_off, vn_ver, vn_file, vn_aux, [(vh, vf, vo, vn), ...])
    changed = False
    while True:
        vn_ver, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from("<HHIII", data, pos)
        fname = get_dynstr(vn_file)
        aux_pos = pos + vn_aux
        kept = []
        stripped_here = []
        for _ in range(vn_cnt):
            vh, vf, vo, vn, vna_next = struct.unpack_from("<IHHII", data, aux_pos)
            vname = get_dynstr(vn)
            parsed = parse_glibc(vname)
            if fname in ("libc.so.6", "libm.so.6") and parsed is not None and parsed > MAX_GLIBC:
                stripped_here.append((vh, vf, vo, vn, vname))
            else:
                kept.append((vh, vf, vo, vn))
            if vna_next == 0:
                break
            aux_pos += vna_next

        if stripped_here:
            changed = True
            for _, _, vo_s, _, vname_s in stripped_here:
                removed[vo_s] = f"{fname}:{vname_s}"

        if kept:
            kept_nodes.append((pos, vn_ver, vn_cnt, vn_file, vn_aux, kept, bool(stripped_here)))
        else:
            changed = True

        if vn_next == 0:
            break
        pos += vn_next

    if not changed:
        return

    # Track section index of .gnu.version_r and .gnu.version for sh_info / sh_type updates
    sec_indices = {}
    for idx in range(e_shnum):
        sh = sec(idx)
        end = data.index(0, shstr_off + sh[0])
        sec_indices[data[shstr_off + sh[0] : end].decode("ascii", "replace")] = idx

    # Update kept Verneed nodes & pack tightly at verneed_off
    if ".dynamic" not in secs:
        raise RuntimeError(f"Missing .dynamic section in {elf_path}")
    dyn_off, dyn_size = secs[".dynamic"][4], secs[".dynamic"][5]

    if kept_nodes:
        packed = bytearray()
        for i, (npos, vn_ver, orig_cnt, vn_file, vn_aux, kept, _had_strip) in enumerate(kept_nodes):
            # Pack 16-byte Verneed header + len(kept)*16 Vernaux entries tightly
            chunk_size = 16 + len(kept) * 16
            nxt_off = chunk_size if (i + 1 < len(kept_nodes)) else 0
            packed.extend(struct.pack("<HHIII", vn_ver, len(kept), vn_file, 16, nxt_off))
            for j, (vh, vf, vo, vn) in enumerate(kept):
                anext = 16 if j + 1 < len(kept) else 0
                packed.extend(struct.pack("<IHHII", vh, vf, vo, vn, anext))
        if len(packed) > verneed_size:
            raise RuntimeError(f"Packed Verneed exceeds section size in {elf_path}")
        data[verneed_off : verneed_off + len(packed)] = packed
        if len(packed) < verneed_size:
            data[verneed_off + len(packed) : verneed_off + verneed_size] = b"\x00" * (verneed_size - len(packed))

        # Update .gnu.version_r sh_info = len(kept_nodes)
        vr_shoff = e_shoff + sec_indices[".gnu.version_r"] * e_shentsize
        struct.pack_into("<I", data, vr_shoff + 44, len(kept_nodes))

        for off in range(dyn_off, dyn_off + dyn_size, 16):
            d_tag, _d_val = struct.unpack_from("<qQ", data, off)
            if d_tag == 0:
                break
            if d_tag == 0x6FFFFFFF:  # DT_VERNEEDNUM
                struct.pack_into("<Q", data, off + 8, len(kept_nodes))
    else:
        # Zero .gnu.version_r and clear .dynamic + section headers cleanly so readelf sees zero warnings
        data[verneed_off : verneed_off + verneed_size] = b"\x00" * verneed_size
        for sname in (".gnu.version_r", ".gnu.version"):
            if sname in sec_indices:
                sh_off = e_shoff + sec_indices[sname] * e_shentsize
                # Keep section header entry valid as SHT_NULL (0), zeroed metadata
                struct.pack_into("<IIQQQQIIQQ", data, sh_off,
                                 secs[sname][0], 0, 0, 0, 0, 0, 0, 0, 0, 0)
        dyn_entries = []
        end_off = dyn_off
        for off in range(dyn_off, dyn_off + dyn_size, 16):
            d_tag, d_val = struct.unpack_from("<qQ", data, off)
            end_off = off + 16
            if d_tag == 0:
                break
            if d_tag not in (0x6FFFFFF0, 0x6FFFFFFE, 0x6FFFFFFF):
                dyn_entries.append((d_tag, d_val))
        dyn_entries.append((0, 0))
        write_off = dyn_off
        for d_tag, d_val in dyn_entries:
            struct.pack_into("<qQ", data, write_off, d_tag, d_val)
            write_off += 16
        while write_off < end_off:
            struct.pack_into("<qQ", data, write_off, 0, 0)
            write_off += 16

    for off in range(versym_off, versym_off + versym_size, 2):
        val, = struct.unpack_from("<H", data, off)
        if val in removed:
            struct.pack_into("<H", data, off, 1)  # VER_NDX_GLOBAL
    elf_path.write_bytes(data)


def fix_patchelf_pt_load_alignment(elf_path: Path):
    """Fix misaligned PT_LOAD segments created by patchelf for glibc 2.23 ld.so."""
    data = bytearray(elf_path.read_bytes())
    e_phoff, = struct.unpack_from("<Q", data, 32)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    fixed = 0
    for idx in range(e_phnum):
        off = e_phoff + idx * e_phentsize
        pt, _, po, pv, _, _, _, pa = struct.unpack_from("<IIQQQQQQ", data, off)
        if pt == 1 and pa > 0x1000 and ((pv - po) & (pa - 1)) != 0:
            if ((pv - po) & 0xFFF) != 0:
                raise RuntimeError(f"PT_LOAD[{idx}] not 4K-aligned in {elf_path}")
            struct.pack_into("<Q", data, off + 48, 0x1000)
            fixed += 1
    if fixed:
        elf_path.write_bytes(data)


def inspect_needed_and_und(elf_path: Path):
    out = subprocess.check_output(
        ["readelf", "-h", "-d", "--dyn-syms", "-W", str(elf_path)],
        env={**os.environ, "LC_ALL": "C"},
        stderr=subprocess.DEVNULL,
        text=True,
        errors="replace",
    )
    is_exec = False
    needed = set()
    und_syms = set()
    for line in out.splitlines():
        if "Type:" in line and "EXEC" in line:
            is_exec = True
        if "(NEEDED)" in line and "[" in line:
            needed.add(line.split("[", 1)[1].split("]", 1)[0])
        if " UND " in line:
            parts = line.split()
            if len(parts) >= 8:
                raw = parts[-1]
                if raw.startswith("(") and len(parts) >= 9:
                    raw = parts[-2]
                und_syms.add(raw.split("@")[0])
    # Also treat PIE executables cleanly via caller path/permissions
    return is_exec, needed, und_syms


def write_md5sums(staging: Path):
    lines = []
    for root, dirs, files in os.walk(staging):
        dirs[:] = sorted(d for d in dirs if d != "DEBIAN")
        if Path(root).relative_to(staging) == Path("DEBIAN"):
            continue
        for fname in sorted(files):
            fpath = Path(root) / fname
            if fpath.is_symlink():
                continue
            h = hashlib.md5()
            with fpath.open("rb") as f:
                while chunk := f.read(1 << 20):
                    h.update(chunk)
            rel = fpath.relative_to(staging).as_posix()
            lines.append(f"{h.hexdigest()}  {rel}\n")
    md5_path = staging / "DEBIAN" / "md5sums"
    md5_path.write_text("".join(lines), encoding="utf-8")
    os.chmod(md5_path, 0o644)


def unpack_upstream_tarball(tar_path: Path, url: str, target_root: Path, unpack_tmp: Path):
    if not tar_path.is_file():
        tar_path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.check_call(["curl", "-fL", url, "-o", str(tar_path)])
    if unpack_tmp.exists():
        shutil.rmtree(unpack_tmp)
    unpack_tmp.mkdir(parents=True)
    subprocess.check_call(["tar", "-xzf", str(tar_path), "-C", str(unpack_tmp)])
    for deb in sorted(unpack_tmp.rglob("*.deb")):
        subprocess.check_call(["dpkg-deb", "-x", str(deb), str(target_root)])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--keep-staging", action="store_true")
    args = parser.parse_args()

    patchelf_bin = find_patchelf()
    staging = BUILD_DIR / "deb-staging"
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)

    # 1. Unpack LibreOffice 26.8.4 DEBs + Spanish language pack DEBs
    tmp_debs = BUILD_DIR / "_tmp_debs"
    unpack_upstream_tarball(LO_DEB_TAR, LO_DEB_URL, staging, tmp_debs / "main")
    unpack_upstream_tarball(LO_LANG_ES_TAR, LO_LANG_ES_URL, staging, tmp_debs / "es")
    shutil.rmtree(tmp_debs)

    # 2. Remove incompatible GTK4/Qt5/Qt6/KF5 plugins
    for rel in REMOVE_FILES:
        p = staging / rel
        if p.exists() or p.is_symlink():
            p.unlink()

    prog_dir = staging / "opt" / "libreoffice26.8" / "program"

    # 3. Install Xenial-built libstdc++.so.6, libgcc_s.so.1, libfreetype.so.6, compat .so, and NSS
    skip_patch = set()

    libgcc_src = GCC_OUT_LIB64 / "libgcc_s.so.1"
    libgcc_dst = prog_dir / "libgcc_s.so.1"
    shutil.copy2(libgcc_src, libgcc_dst)
    subprocess.check_call(["strip", "--strip-debug", str(libgcc_dst)])
    os.chmod(libgcc_dst, 0o755)
    skip_patch.add(libgcc_dst)

    libstd_src = GCC_OUT_LIB64 / "libstdc++.so.6.0.32"
    libstd_real = prog_dir / "libstdc++.so.6.0.32"
    shutil.copy2(libstd_src, libstd_real)
    subprocess.check_call(["strip", "--strip-debug", str(libstd_real)])
    os.chmod(libstd_real, 0o755)
    libstd_soname = prog_dir / "libstdc++.so.6"
    if libstd_soname.exists() or libstd_soname.is_symlink():
        libstd_soname.unlink()
    os.symlink("libstdc++.so.6.0.32", libstd_soname)
    skip_patch.add(libstd_real)

    ft_real = prog_dir / "libfreetype.so.6.20.2"
    shutil.copy2(FREETYPE_LIB, ft_real)
    subprocess.check_call(["strip", "--strip-debug", str(ft_real)])
    os.chmod(ft_real, 0o755)
    ft_soname = prog_dir / "libfreetype.so.6"
    if ft_soname.exists() or ft_soname.is_symlink():
        ft_soname.unlink()
    os.symlink("libfreetype.so.6.20.2", ft_soname)
    skip_patch.add(ft_real)

    compat_dst = prog_dir / "liblibreoffice_xenial_compat.so"
    shutil.copy2(COMPAT_LIB, compat_dst)
    subprocess.check_call(["strip", "--strip-debug", str(compat_dst)])
    os.chmod(compat_dst, 0o755)
    skip_patch.add(compat_dst)

    for nss_name in NSS_LIBS:
        src = FF_NSS_DIR / nss_name
        dst = prog_dir / nss_name
        shutil.copy2(src, dst)
        os.chmod(dst, 0o755)
        # Keep Firefox relrhack-linked NSS libraries untouched by patchelf so _relrhack_wrap_init stays intact
        skip_patch.add(dst)

    # 4. Compute symbol sets for Xenial split libraries and compat shim
    compat_syms = defined_syms(compat_dst)
    libc_syms = defined_syms(XENIAL_SYSROOT / "lib/x86_64-linux-gnu/libc.so.6")
    pthread_syms = defined_syms(XENIAL_SYSROOT / "lib/x86_64-linux-gnu/libpthread.so.0") - libc_syms
    dl_syms = defined_syms(XENIAL_SYSROOT / "lib/x86_64-linux-gnu/libdl.so.2") - libc_syms
    rt_syms = defined_syms(XENIAL_SYSROOT / "lib/x86_64-linux-gnu/librt.so.1") - libc_syms
    util_syms = defined_syms(XENIAL_SYSROOT / "lib/x86_64-linux-gnu/libutil.so.1") - libc_syms

    top_execs = {
        "soffice.bin", "oosplash", "python.bin", "unopkg.bin", "gengal.bin",
        "uno.bin", "xpdfimport", "opencltest", "minidump_upload", "regview",
        "javaldx", "uri-encode",
    }

    elf_targets = [
        p for p in (staging / "opt" / "libreoffice26.8").rglob("*")
        if is_elf(p) and p not in skip_patch
    ]

    def process_elf(elf_path: Path):
        strip_future_glibc_verneed(elf_path)
        _, needed, und = inspect_needed_and_und(elf_path)
        to_add = []
        if (und & pthread_syms) and "libpthread.so.0" not in needed:
            to_add.append("libpthread.so.0")
        if (und & dl_syms) and "libdl.so.2" not in needed:
            to_add.append("libdl.so.2")
        if (und & rt_syms) and "librt.so.1" not in needed:
            to_add.append("librt.so.1")
        if (und & util_syms) and "libutil.so.1" not in needed:
            to_add.append("libutil.so.1")
        if (elf_path.name in top_execs or (und & compat_syms)) and "liblibreoffice_xenial_compat.so" not in needed:
            to_add.append("liblibreoffice_xenial_compat.so")

        cmd = [patchelf_bin]
        for lib in to_add:
            cmd.extend(["--add-needed", lib])
        cmd.extend(["--force-rpath", "--set-rpath", "/opt/libreoffice26.8/program:$ORIGIN", str(elf_path)])
        subprocess.check_call(cmd)
        fix_patchelf_pt_load_alignment(elf_path)

    with ThreadPoolExecutor(max_workers=16) as pool:
        list(pool.map(process_elf, elf_targets))
    print(f"Patched {len(elf_targets)} upstream ELFs (+ {len(skip_patch)} bundled Xenial runtime ELFs)")

    # Verify GLIBC <= 2.23 on every ELF with zero readelf warnings
    all_elfs = [p for p in (staging / "opt" / "libreoffice26.8").rglob("*") if is_elf(p)]
    bad = []
    warn_files = []
    for p in all_elfs:
        proc = subprocess.run(["readelf", "-V", str(p)], env={**os.environ, "LC_ALL": "C"}, text=True, capture_output=True)
        if proc.stderr.strip():
            warn_files.append((p.name, proc.stderr.strip()))
        for m in re.finditer(r"\b(GLIBC_[0-9.]+)\b", proc.stdout):
            v = parse_glibc(m.group(1))
            if v and v > MAX_GLIBC:
                bad.append((p.name, m.group(1)))
    if bad:
        raise RuntimeError(f"Found GLIBC > 2.23 symbols: {bad[:10]}")
    if warn_files:
        raise RuntimeError(f"Unexpected readelf warnings: {warn_files[:5]}")
    print(f"Verified all {len(all_elfs)} ELFs require GLIBC <= 2.23 (0 readelf warnings)")

    # 4b. Clean GTK >= 3.20 .ui properties so GTK 3.18 GtkBuilder loads all dialogs cleanly
    ui_cfg = staging / "opt" / "libreoffice26.8" / "share" / "config" / "soffice.cfg"
    ui_ver_rx = re.compile(r'(<requires\s+lib="gtk\+"\s+version=")(?:3\.2[0-9]|3\.19)("\s*/?>)')
    ui_prop_rx = re.compile(
        r'<property\s+name="(?:constrain[-_]to|propagate[-_]natural[-_](?:width|height)|(?:min|max)[-_]content[-_](?:width|height))"[^>]*>.*?</property>\s*',
        re.DOTALL,
    )
    ui_ver_cnt = 0
    ui_prop_cnt = 0
    for ui_path in ui_cfg.rglob("*.ui"):
        txt = ui_path.read_text("utf-8", "replace")
        txt2, n1 = ui_ver_rx.subn(r"\g<1>3.18\2", txt)
        txt3, n2 = ui_prop_rx.subn("", txt2)
        if n1 or n2:
            ui_path.write_text(txt3, "utf-8")
            ui_ver_cnt += n1
            ui_prop_cnt += n2
    print(f"Normalized {ui_ver_cnt} .ui GTK version tags and stripped {ui_prop_cnt} GTK >= 3.20 properties")

    # 5. Clean /usr/bin symlinks (avoid /usr/local/bin; desktop Exec uses libreoffice26.8)
    usr_local = staging / "usr" / "local"
    if usr_local.exists():
        shutil.rmtree(usr_local)
    usr_bin = staging / "usr" / "bin"
    usr_bin.mkdir(parents=True, exist_ok=True)
    os.symlink("/opt/libreoffice26.8/program/soffice", usr_bin / "libreoffice26.8")
    for link_name, target_prog in DIVERT_CMDS:
        os.symlink(f"/opt/libreoffice26.8/program/{target_prog}", usr_bin / link_name)

    # 6. Install README.Ubuntu16.04
    doc_dir = staging / "usr" / "share" / "doc" / "libreoffice26.8"
    doc_dir.mkdir(parents=True, exist_ok=True)
    (doc_dir / "README.Ubuntu16.04").write_text(
        "LibreOffice 26.8.4 (en-US + es) for Ubuntu 16.04 LTS (GLIBC 2.23)\n\n"
        "Adapted from The Document Foundation official 26.8.4.1 release for\n"
        "Ubuntu 16.04 LTS (Xenial Xerus, GLIBC 2.23 / GTK 3.18.9 / GCC 5.4):\n"
        "- Bundles GCC 13.3.0 libstdc++.so.6.0.32 + libgcc_s.so.1 compiled against\n"
        "  GLIBC 2.23 headers for full C++20 runtime support (GLIBCXX_3.4.32).\n"
        "- Bundles FreeType 2.13.3 (libfreetype.so.6) and NSS/NSPR (NSS >= 3.59)\n"
        "  compiled against GLIBC <= 2.23 for Skia, PDFium, and document signing.\n"
        "- Includes liblibreoffice_xenial_compat.so implementing GLIBC 2.25..2.34\n"
        "  APIs and GTK 3.22/GDK 3.22/ATK 2.36 shims on top of GTK 3.18.9.\n"
        "- Removed GTK4, Qt5/KF5, and Qt6 plugins unavailable on Ubuntu 16.04;\n"
        "  uses GTK3 and X11 (gen) VCL backends.\n",
        encoding="utf-8",
    )

    # 7. Debian control & maintainer scripts (divert /usr/bin/* safely if distro LO 5.x exists)
    debian_dir = staging / "DEBIAN"
    debian_dir.mkdir(parents=True, exist_ok=True)

    divert_add = "\n".join(
        f'        dpkg-divert --package libreoffice26.8 --add --rename --divert "/usr/bin/{name}.ubuntu" "/usr/bin/{name}" || true'
        for name, _ in DIVERT_CMDS
    )
    divert_rem = "\n".join(
        f'        dpkg-divert --package libreoffice26.8 --remove --rename --divert "/usr/bin/{name}.ubuntu" "/usr/bin/{name}" || true'
        for name, _ in DIVERT_CMDS
    )

    preinst = debian_dir / "preinst"
    preinst.write_text(
        "#!/bin/sh\nset -e\n"
        'if [ "$1" = "install" ] || [ "$1" = "upgrade" ]; then\n'
        f"{divert_add}\n"
        "fi\n",
        encoding="utf-8",
    )
    os.chmod(preinst, 0o755)

    postinst = debian_dir / "postinst"
    postinst.write_text(
        "#!/bin/sh\nset -e\n"
        'if [ "$1" = "configure" ]; then\n'
        "    if command -v update-mime-database >/dev/null 2>&1; then\n"
        "        update-mime-database /usr/share/mime || true\n"
        "    fi\n"
        "    if command -v update-desktop-database >/dev/null 2>&1; then\n"
        "        update-desktop-database -q /usr/share/applications || true\n"
        "    fi\n"
        "    if command -v gtk-update-icon-cache >/dev/null 2>&1 && [ -d /usr/share/icons/hicolor ]; then\n"
        "        gtk-update-icon-cache -f -q /usr/share/icons/hicolor || true\n"
        "    fi\n"
        "fi\n",
        encoding="utf-8",
    )
    os.chmod(postinst, 0o755)

    postrm = debian_dir / "postrm"
    postrm.write_text(
        "#!/bin/sh\nset -e\n"
        'if [ "$1" = "remove" ] || [ "$1" = "abort-install" ] || [ "$1" = "disappear" ]; then\n'
        f"{divert_rem}\n"
        "    if command -v update-mime-database >/dev/null 2>&1 && [ -d /usr/share/mime ]; then\n"
        "        update-mime-database /usr/share/mime || true\n"
        "    fi\n"
        "    if command -v update-desktop-database >/dev/null 2>&1 && [ -d /usr/share/applications ]; then\n"
        "        update-desktop-database -q /usr/share/applications || true\n"
        "    fi\n"
        "fi\n",
        encoding="utf-8",
    )
    os.chmod(postrm, 0o755)

    triggers = debian_dir / "triggers"
    triggers.write_text(
        "activate-noawait desktop-file-utils\n"
        "activate-noawait shared-mime-info\n",
        encoding="utf-8",
    )
    os.chmod(triggers, 0o644)

    du_out = subprocess.check_output(["du", "-sk", str(staging / "opt"), str(staging / "usr")], text=True)
    installed_size = sum(int(line.split()[0]) for line in du_out.strip().splitlines())

    depends = (
        "libc6 (>= 2.23), "
        "libgtk-3-0 (>= 3.18.0), "
        "libglib2.0-0 (>= 2.48.0), "
        "libatk1.0-0 (>= 2.18.0), "
        "libcairo2 (>= 1.14.0), "
        "libpango-1.0-0 (>= 1.38.0), "
        "libpangocairo-1.0-0 (>= 1.38.0), "
        "libgdk-pixbuf2.0-0 (>= 2.32.0), "
        "libfontconfig1 (>= 2.11.0), "
        "libharfbuzz0b (>= 1.0.0), "
        "libpng12-0 (>= 1.2.54), "
        "zlib1g, "
        "libx11-6, "
        "libx11-xcb1, "
        "libxcb1, "
        "libxext6, "
        "libxinerama1, "
        "libxrandr2, "
        "libxrender1, "
        "libice6, "
        "libsm6, "
        "libuuid1, "
        "libdbus-1-3, "
        "libcups2, "
        "libavahi-common3, "
        "libavahi-client3, "
        "libkrb5-3, "
        "libgssapi-krb5-2, "
        "libcomerr2, "
        "ca-certificates, "
        "fonts-dejavu-core | ttf-dejavu-core, "
        "hicolor-icon-theme"
    )
    recommends = (
        "adwaita-icon-theme, "
        "librsvg2-common, "
        "libgl1-mesa-glx | libgl1, "
        "libegl1-mesa | libegl1, "
        "libgstreamer1.0-0, "
        "libgstreamer-plugins-base1.0-0, "
        "default-jre | openjdk-8-jre, "
        "fonts-liberation, "
        "xdg-utils"
    )
    control_text = (
        "Package: libreoffice26.8\n"
        f"Version: {DEFAULT_VERSION}-1~ubuntu16.04\n"
        "Section: editors\n"
        "Priority: optional\n"
        "Architecture: amd64\n"
        f"Installed-Size: {installed_size}\n"
        "Maintainer: Jercrox <jercrox@users.noreply.github.com>\n"
        "Pre-Depends: dpkg (>= 1.14.0)\n"
        f"Depends: {depends}\n"
        f"Recommends: {recommends}\n"
        "Provides: libreoffice, libreoffice-writer, libreoffice-calc, libreoffice-impress, libreoffice-draw, libreoffice-base, libreoffice-math, libreoffice-l10n-es\n"
        "Conflicts: libreoffice26.8-debian-menus, libobasis26.8-core\n"
        "Replaces: libreoffice26.8-debian-menus, libobasis26.8-core\n"
        "Homepage: https://www.libreoffice.org\n"
        f"Description: Office productivity suite - LibreOffice {DEFAULT_VERSION} (Ubuntu 16.04)\n"
        f" Official LibreOffice {DEFAULT_VERSION}.1 (English + Spanish language pack)\n"
        " adapted for Ubuntu 16.04 LTS (Xenial Xerus, GLIBC 2.23, GTK 3.18).\n"
        " Bundles GCC 13 libstdc++.so.6, FreeType 2.13.3, NSS/NSPR, and a\n"
        " GLIBC 2.25..2.34 / GTK 3.22 compatibility shim library.\n"
    )
    ctrl_path = debian_dir / "control"
    ctrl_path.write_text(control_text, encoding="utf-8")
    os.chmod(ctrl_path, 0o644)

    write_md5sums(staging)

    os.chmod(staging, 0o755)
    for item in staging.rglob("*"):
        if item.is_dir() and not item.is_symlink():
            os.chmod(item, 0o755)

    if args.output.exists():
        args.output.unlink()

    subprocess.check_call([
        "dpkg-deb", "--root-owner-group", "-Zxz", "-b", str(staging), str(args.output)
    ])
    if not args.keep_staging:
        shutil.rmtree(staging)
    print(f"Built {args.output}")


if __name__ == "__main__":
    main()
