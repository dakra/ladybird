#!/usr/bin/env python3
#
# Copyright (c) 2026-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

"""Pack the server zweipunkt of a build into an archive that runs where it is unpacked.

The archive holds one directory with zweipunkt, its helper processes, the libraries and resources they need and the
licence notices. The build has to be one of zweipunkt alone. It is only read.

With --sources there is a second archive, with the source code of the libraries under the LGPL and, on Linux, of those
from Debian packages. It needs the target third_party_sources and, on Linux, source packages in the sources of apt.

    Meta/ladybird.py vcpkg --preset Distribution
    cmake --preset Distribution -C UI/Zweipunkt/standalone.cmake
    ninja -C Build/distribution zweipunkt
    Meta/package-zweipunkt.py Build/distribution /tmp
"""

from __future__ import annotations

import argparse
import functools
import os
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from pathlib import Path

MACOS = sys.platform == "darwin"

# What a system has to bring. The modules that libpipewire loads have to be of its own version.
LINUX_SYSTEM_LIBRARIES = re.compile(
    r"(ld-linux.*|lib(c|m|mvec|dl|rt|pthread|resolv|stdc\+\+|gcc_s|pipewire-0\.3))\.so\.\d+"
)

BUNDLE_IDENTIFIER = "io.github.dakra.zweipunkt"

RELEASE_URL = "https://github.com/dakra/zweipunkt/releases/tag/v{version}"


def run(*command: str | Path, directory: Path | None = None) -> str:
    result = subprocess.run(
        [str(argument) for argument in command], capture_output=True, text=True, cwd=directory, check=False
    )
    if result.returncode != 0:
        sys.exit(f"error: {' '.join(map(str, command))}: {result.stderr.strip()}")
    return result.stdout


def linked_libraries(binary: Path) -> list[str]:
    if not MACOS:
        return re.findall(r"\(NEEDED\).*\[(.+)\]", run("readelf", "-d", binary))
    own_name = run("otool", "-D", binary).splitlines()[1:]
    names = re.findall(r"^\s+(\S+) \(", run("otool", "-L", binary), re.MULTILINE)
    return [name for name in names if name not in own_name and not name.startswith(("/usr/lib/", "/System/Library/"))]


@functools.cache
def linux_loader_paths(binary: Path) -> dict[str, str]:
    return dict(re.findall(r"^\s+(\S+) => (/\S+)", run("ldd", binary), re.MULTILINE))


def find_library(name: str, binary: Path, directories: list[Path]) -> Path | None:
    """The file of the library that the built `binary` links as `name`, or None if the system brings it."""
    if not MACOS and LINUX_SYSTEM_LIBRARIES.fullmatch(name):
        return None
    for directory in directories:
        if (path := directory / name.removeprefix("@rpath/")).exists():
            return path
    if not MACOS and (path := linux_loader_paths(binary).get(name)):
        return Path(path)
    sys.exit(f"error: {binary} links {name}, which is in none of {', '.join(map(str, directories))}")


def collect_libraries(programs: list[Path], directories: list[Path]) -> dict[str, Path]:
    """The libraries that the programs need, by the file names that they are looked up by."""
    libraries: dict[str, Path] = {}
    pending = list(programs)
    if not MACOS:
        # LibMediaCodecs loads these at run time.
        for name in ("libavcodec-ladybird", "libswresample-ladybird"):
            found = [path for path in directories[1].glob(f"{name}.so.*") if path.name.count(".") == 2]
            if len(found) != 1:
                sys.exit(f"error: {len(found)} libraries {name}.so.* in {directories[1]}")
            libraries[found[0].name] = found[0]
            pending.append(found[0])
    while pending:
        binary = pending.pop()
        for name in linked_libraries(binary):
            path = find_library(name, binary, directories)
            if path and path.name not in libraries:
                libraries[path.name] = path
                pending.append(path)
    return libraries


def make_relocatable(binary: Path, is_program: bool, patchelf: str) -> None:
    """Strip `binary` and make it look for libraries in the bundle only."""
    binary.chmod(0o755)
    if MACOS:
        run("strip", *(("-u", "-r") if is_program else ("-x",)), binary)
        commands = re.findall(r"cmd LC_RPATH\n.*\n\s+path (.+) \(offset", run("otool", "-l", binary))
        arguments = [argument for path in commands for argument in ("-delete_rpath", path)]
        if is_program:
            arguments += ["-add_rpath", "@executable_path/../lib"]
        if arguments:
            run("install_name_tool", *arguments, binary)
        return
    run("strip", "--strip-unneeded", binary)
    runpath = "$ORIGIN/../lib" if is_program else "$ORIGIN"
    # patchelf can break the data library of ICU, which has the right runpath, as all libraries from vcpkg do.
    if re.findall(r"\(RUNPATH\).*\[(.*)\]", run("readelf", "-d", binary)) != [runpath]:
        run(patchelf, "--set-rpath", runpath, binary)


def sign(app: Path, build: Path, programs: list[Path], libraries: list[Path], scratch: Path) -> None:
    """Sign the code ad hoc, with the entitlements of the build but the one that lets debuggers attach."""
    for library in libraries:
        run("codesign", "--sign", "-", "--force", library)
    # Signing the main program of a bundle seals the bundle, so it comes last.
    for program in sorted(programs, key=lambda path: path.name == "zweipunkt"):
        found = list(build.glob(f"*/*/{program.name}.entitlements"))
        if len(found) != 1:
            sys.exit(f"error: {len(found)} files with the entitlements of {program.name} in {build}")
        entitlements = plistlib.loads(found[0].read_bytes())
        entitlements.pop("com.apple.security.get-task-allow", None)
        file = scratch / f"{program.name}.entitlements"
        file.write_bytes(plistlib.dumps(entitlements))
        run("codesign", "--sign", "-", "--force", "--options", "runtime", "--entitlements", file, program)
    run("codesign", "--verify", "--deep", "--strict", app)


def write_property_list(path: Path, version: str, minimum_system_version: str) -> None:
    location = "A website that you allowed to know your location asks for it."
    properties = {
        "CFBundleExecutable": "zweipunkt",
        "CFBundleIdentifier": BUNDLE_IDENTIFIER,
        "CFBundleName": "zweipunkt",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": version,
        "LSBackgroundOnly": True,
        "LSFileQuarantineEnabled": True,
        "LSMinimumSystemVersion": minimum_system_version,
        "NSCameraUsageDescription": "A website that you allowed to use the camera asks for it.",
        "NSLocationUsageDescription": location,
        "NSLocationWhenInUseUsageDescription": location,
        "NSMicrophoneUsageDescription": "A website that you allowed to use the microphone asks for it.",
    }
    path.write_bytes(plistlib.dumps(properties))


def packages_of_libraries(libraries: list[Path]) -> list[str]:
    """The Debian packages of the build system that the libraries come from."""
    return sorted({run("dpkg", "-S", library.resolve()).split(":")[0] for library in libraries})


def copy_notices_of_packages(packages: list[str], destination: Path) -> None:
    """Copy the licence notices of Debian packages.

    They name the files of licences that are in all of Debian's systems, which are copied too.
    """
    common_licenses = Path("/usr/share/common-licenses")
    for package in packages:
        (destination / common_licenses.name).mkdir(parents=True, exist_ok=True)
        notice = Path(shutil.copyfile(f"/usr/share/doc/{package}/copyright", destination / f"{package}.txt"))
        for name in re.findall(rf"{common_licenses}/([\w.+-]*\w)", notice.read_text(errors="replace")):
            shutil.copyfile(common_licenses / name, destination / common_licenses.name / name)


def write_note_on_sources(path: Path, version: str, archive: Path) -> None:
    path.write_text(
        "The source code of zweipunkt is at\n\n"
        f"    {RELEASE_URL.format(version=version)}\n\n"
        f"The archive {archive.name} there has that of the libraries under the GNU\n"
        "Lesser General Public License and of those in the directory licenses, if there is one. That of each Rust crate in\n"
        "LICENSES.txt is at\n\n"
        "    https://crates.io/crates/NAME/VERSION\n\n"
        "zweipunkt contains the Public Suffix List, which is under the Mozilla Public License 2.0. Its source is at\n\n"
        "    https://github.com/publicsuffix/list\n"
    )


def pack_sources(archive: Path, build: Path, packages: list[str], scratch: Path) -> None:
    """Pack the source code of the vcpkg ports under the LGPL and of the Debian packages."""
    directory = scratch / archive.stem
    directory.mkdir()
    if packages:
        wanted = run("dpkg-query", "-W", "-f", "${source:Package}=${source:Version}\n", *packages).split()
        run("apt-get", "source", "--download-only", *sorted(set(wanted)), directory=directory)
    with tarfile.open(archive, "w") as tar, tarfile.open(build / "third-party-sources.tar") as ports:
        tar.add(directory, directory.name, filter=without_owner)
        for port in ports:
            port.name = f"{directory.name}/{port.name}"
            tar.addfile(without_owner(port), ports.extractfile(port))


def verify(root: Path, programs: list[Path], libraries: list[Path], build: Path) -> None:
    for binary in [*programs, *libraries]:
        if MACOS:
            commands = run("otool", "-l", binary)
        else:
            commands = run("readelf", "-d", binary)
        if str(build) in commands or "/vcpkg" in commands:
            sys.exit(f"error: {binary.relative_to(root)} refers to the build tree")
        for name in linked_libraries(binary):
            if MACOS and not name.startswith("@rpath/"):
                sys.exit(f"error: {binary.relative_to(root)} links {name} and not a library of the bundle")
            file_name = name.removeprefix("@rpath/")
            if "Qt" in file_name or "Sparkle" in file_name:
                sys.exit(f"error: {binary.relative_to(root)} links {name}")
            if (libraries[0].parent / file_name).exists():
                continue
            if MACOS or not LINUX_SYSTEM_LIBRARIES.fullmatch(file_name):
                sys.exit(f"error: {binary.relative_to(root)} links {name}, which is not in the bundle")


def without_owner(member: tarfile.TarInfo) -> tarfile.TarInfo:
    member.uid = member.gid = 0
    member.uname = member.gname = ""
    return member


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=Path, help="the directory of a finished build")
    parser.add_argument("output", type=Path, help="the directory to write the archive to")
    parser.add_argument("--sources", action="store_true", help="also pack the source code of libraries")
    parser.add_argument("--patchelf", default="patchelf", help="the program patchelf, which Linux needs")
    arguments = parser.parse_args()
    build = arguments.build.resolve()
    source = Path(__file__).resolve().parent.parent

    cache = dict(re.findall(r"^(\w+):\w+=(.*)$", (build / "CMakeCache.txt").read_text(), re.MULTILINE))
    if cache.get("ZWEIPUNKT_ONLY") != "ON":
        sys.exit(f"error: {build} is not configured with UI/Zweipunkt/standalone.cmake")
    if not MACOS and not shutil.which(arguments.patchelf):
        sys.exit(f"error: no program {arguments.patchelf}")
    if cache.get("LADYBIRD_BASELINE_CPU_TARGET") != "ON":
        print("warning: this build is for the processor of this machine; use the preset Distribution", file=sys.stderr)
    if arguments.sources and not (build / "third-party-sources.tar").exists():
        sys.exit(f"error: the target third_party_sources is not built in {build}")
    if MACOS:
        built_contents = build / "bin" / "Zweipunkt.app" / "Contents"
        built_programs = sorted((built_contents / "MacOS").iterdir())
        built_resources = built_contents / "Resources"
    else:
        built_programs = [build / "bin" / "zweipunkt", *sorted((build / "libexec").glob("ladybird-*"))]
        built_resources = build / "share" / "Lagom"
    directories = [build / "lib", build / "vcpkg_installed" / cache["VCPKG_TARGET_TRIPLET"] / "lib"]

    version = run(next(p for p in built_programs if p.name == "zweipunkt"), "--version").split()[1]
    architecture = {"aarch64": "arm64"}.get(platform.machine(), platform.machine())
    name = f"zweipunkt-{version}-{'macos' if MACOS else 'linux'}-{architecture}"

    arguments.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as scratch_directory:
        scratch = Path(scratch_directory)
        root = scratch / name
        (root / "bin").mkdir(parents=True)
        if MACOS:
            app = root / "Zweipunkt.app"
            programs_directory = helpers_directory = app / "Contents" / "MacOS"
            libraries_directory = app / "Contents" / "lib"
            resources = app / "Contents" / "Resources"
            (root / "bin" / "zweipunkt").symlink_to("../Zweipunkt.app/Contents/MacOS/zweipunkt")
        else:
            programs_directory = root / "bin"
            helpers_directory = root / "libexec"
            libraries_directory = root / "lib"
            resources = root / "share" / "Lagom"
        for directory in (programs_directory, helpers_directory, libraries_directory):
            directory.mkdir(parents=True, exist_ok=True)

        programs = []
        for program in built_programs:
            directory = programs_directory if program.name == "zweipunkt" else helpers_directory
            programs.append(Path(shutil.copy(program, directory)))
        built_libraries = collect_libraries(built_programs, directories)
        libraries = [Path(shutil.copy(path, libraries_directory / name)) for name, path in built_libraries.items()]
        shutil.copytree(built_resources, resources)
        shutil.copy(source / "LICENSE", root)
        shutil.copy(build / "LICENSES.txt", root)
        sources = arguments.output / f"{name}-sources.tar"
        if arguments.sources:
            write_note_on_sources(root / "SOURCES.txt", version, sources)

        for binary in programs + libraries:
            make_relocatable(binary, binary in programs, arguments.patchelf)
        packages = []
        if MACOS:
            minimum_system_version = re.findall(r"^\s+minos (\S+)", run("otool", "-l", programs[0]), re.MULTILINE)[0]
            write_property_list(app / "Contents" / "Info.plist", version, minimum_system_version)
            sign(app, build, programs, libraries, scratch)
        else:
            system_libraries = [path for path in built_libraries.values() if not path.is_relative_to(build)]
            packages = packages_of_libraries(system_libraries)
            copy_notices_of_packages(packages, root / "licenses")
        verify(root, programs, libraries, build)

        archive = arguments.output / f"{name}.tar.xz"
        with tarfile.open(archive, "w:xz") as tar:
            tar.add(root, name, filter=without_owner)
        if arguments.sources:
            pack_sources(sources, build, packages, scratch)
            print(f"{sources}: {os.path.getsize(sources) >> 20} MiB")
        unpacked = sum(path.lstat().st_size for path in root.rglob("*") if path.is_file() and not path.is_symlink())

    print(f"{archive}: {os.path.getsize(archive) >> 20} MiB, {unpacked >> 20} MiB unpacked, "
          f"{len(programs)} programs, {len(libraries)} libraries")  # fmt: skip


if __name__ == "__main__":
    main()
