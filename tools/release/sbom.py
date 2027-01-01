#!/usr/bin/env python3
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

"""CycloneDX SBOM of a mariadb-restd package.

Subcommands:

  generate   Writes the SBOM into an install tree. cmake/sbom.cmake runs it
             as the last install rule when WITH_SBOM is ON, so CPack packs it
             (docs/sbom.cdx.json) and the release publishes the same file
             next to the package as <package>.cdx.json.
  check      Checks the SBOM of an unpacked package against the package
             itself (tools/release/verify_package.sh runs it).

Follows MariaDB Shell's scripts/sbom.py, cut down to what this package
holds. The SBOM is made from what the build used, not from what a scanner
can recognize in the binaries afterwards; statically linked and header-only
code leaves nothing a scanner can find. Its sources:

  vcpkg ports     the vcpkg.spdx.json vcpkg writes for every port of the
                  target triplet (libmariadb, OpenSSL, ICU, zlib): the
                  version it resolved, license, purl, source archive and
                  hash. The port's file list (vcpkg_installed/vcpkg/info)
                  says which package files are its own.
  libjitexecutor  the GraalVM native image built from ext/polyglot: the
                  GraalVM release and Graal source commit pinned in
                  cmake/bootstrap_jit_executor.cmake, and the polyglot Maven
                  artifacts pinned in ext/polyglot/pom.xml. The release build
                  often takes the library from its cache instead of building
                  it; the cache key hashes those same files, so they describe
                  the cached library too.
  vendored code   the libraries in extra/ that reach the package: libcno
                  (with picohttpparser) and rapidjson.
  MySQL Router    the daemon is a fork of MySQL Router's MRS plugin: recorded
                  as the root component's pedigree (ROUTER_FORK), without a
                  CPE, so scanners do not report every MySQL Router advisory
                  against code that no longer follows it.
  VC++ runtime    the DLLs InstallRequiredSystemLibraries puts next to the
                  executables on Windows.

Every component lists the package files that are its own
(evidence.occurrences), so check can tell when the package ships a native
file no component accounts for: a dependency added without the SBOM
knowing.
"""

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import uuid

SPEC_VERSION = "1.6"
SBOM_PATH = "docs/sbom.cdx.json"
PRODUCT = "mariadb-restd"
REPO_URL = "https://github.com/mariadb-corporation/rest-daemon"
SUPPLIER = {"name": "MariaDB plc", "url": ["https://mariadb.com"]}
PROP = "mariadb-restd:"  # prefix of the properties this script adds

# vcpkg port -> (NVD vendor, NVD product), so scanners can match the port's
# CVEs: vcpkg's purl type is one no vulnerability database indexes. A port
# missing here fails generate, until it is added here or to PORT_NO_CPE.
PORT_CPES = {
    "icu": ("icu-project", "international_components_for_unicode"),
    "libmariadb": ("mariadb", "connector\\/c"),
    "openssl": ("openssl", "openssl"),
    "zlib": ("zlib", "zlib"),
}
PORT_NO_CPE = {}

# The upstream the daemon was forked from (CLAUDE.md, "Upstream source"): no
# history is kept and there is no upstream sync, so this changes only if the
# fork is ever rebased.
ROUTER_FORK = {
    "name": "mysql-router",
    "version": "26.7.0",
    "commit": "06a5c1c99c377fc41b2eba1ea244e8b220bdc3c8",
}

# The package files that are the daemon's own: its executables, its internal
# libraries (librestd*.so.1, restd_*.dll) and its plugin modules
# (lib/mariadb-restd/*.so, lib/*.dll on Windows).
OWN_FILES = re.compile(
    r"bin/mariadb-restd[\w-]*(\.exe)?"
    r"|(.*/)?(lib)?restd\w*(\.\d+)*\.(so|dylib|dll)(\.\d+)*"
    r"|lib/(mariadb-restd/)?(?!lib)\w+\.(so|dll)")


class Error(Exception):
    pass


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------

def _read_json(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def _read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def _rel(root, path):
    return os.path.relpath(path, root).replace(os.sep, "/")


def _walk_files(root):
    """Package-relative paths of every file and symlink under root."""
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            yield _rel(root, os.path.join(dirpath, name))


def _is_native(path):
    """A binary the loader runs: ELF, Mach-O or PE, symlinks left out (they
    point at a file that is counted itself)."""
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    try:
        with open(path, "rb") as f:
            magic = f.read(4)
    except OSError:
        return False
    return (magic == b"\x7fELF"
            or magic in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe",
                         b"\xfe\xed\xfa\xcf", b"\xfe\xed\xfa\xce",
                         b"\xca\xfe\xba\xbe")
            or magic[:2] == b"MZ")


def _git(path, *args):
    try:
        out = subprocess.run(["git", "-C", path, *args], capture_output=True,
                             text=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        return None
    return out.stdout.strip() or None


def _search(path, pattern, what):
    m = re.search(pattern, _read(path), re.M)
    if not m:
        raise Error(f"no {what} in {path}")
    return m.group(1)


def _matching(files, pattern):
    rx = re.compile(pattern)
    return [f for f in files if rx.fullmatch(f)]


def _cpe(vendor, product, version):
    return f"cpe:2.3:a:{vendor}:{product}:{version}:*:*:*:*:*:*:*"


def _licenses(expression):
    if not expression or expression in ("NOASSERTION", "NONE"):
        return None
    if re.fullmatch(r"[A-Za-z0-9.+-]+", expression):
        return [{"license": {"id": expression}}]
    return [{"expression": expression}]


def _component(ref, name, version, *, ctype="library", purl=None, cpe=None,
               license=None, description=None, supplier=None, source=None,
               occurrences=(), refs=(), hashes=(), properties=()):
    comp = {"type": ctype, "bom-ref": ref, "name": name}
    if supplier:
        comp["supplier"] = supplier
    if version:
        comp["version"] = version
    if description:
        comp["description"] = description
    lic = _licenses(license)
    if lic:
        comp["licenses"] = lic
    if purl:
        comp["purl"] = purl
    if cpe:
        comp["cpe"] = cpe
    if hashes:
        comp["hashes"] = list(hashes)
    if refs:
        comp["externalReferences"] = list(refs)
    props = []
    if source:
        props.append({"name": PROP + "source", "value": source})
    props += [{"name": PROP + k, "value": v} for k, v in properties]
    if props:
        comp["properties"] = props
    occ = sorted(set(occurrences))
    if occ:
        comp["evidence"] = {"occurrences": [{"location": o} for o in occ]}
    return comp


# ---------------------------------------------------------------------------
# Collectors. Each returns components; `files` is the list of
# package-relative paths of the install tree.
# ---------------------------------------------------------------------------

def _vcpkg_components(installed, triplet, files):
    share = os.path.join(installed, triplet, "share")
    info = os.path.join(installed, "vcpkg", "info")
    if not os.path.isdir(share):
        raise Error(f"no vcpkg ports for triplet {triplet} under {installed}")

    by_name = {}
    for f in files:
        by_name.setdefault(f.rsplit("/", 1)[-1], []).append(f)

    comps = []
    for port in sorted(os.listdir(share)):
        spdx_path = os.path.join(share, port, "vcpkg.spdx.json")
        # vcpkg's own build helpers (vcpkg-cmake, ...) are host ports; where
        # the host triplet is the target one (Windows) they sit among the
        # target's ports.
        if port.startswith("vcpkg-") or not os.path.isfile(spdx_path):
            continue
        spdx = _read_json(spdx_path)
        pkg = next(p for p in spdx["packages"] if p["SPDXID"] == "SPDXRef-port")
        # vcpkg writes "<upstream version>#<port version>" once a port has
        # been revised; the upstream version is what advisories name.
        version, _, port_version = pkg["versionInfo"].partition("#")
        purl = next((r["referenceLocator"] for r in pkg.get("externalRefs", [])
                     if r.get("referenceType") == "purl"), None)
        if port in PORT_CPES:
            cpe = _cpe(*PORT_CPES[port], version)
        elif port in PORT_NO_CPE:
            cpe = None
        else:
            raise Error(f"vcpkg port '{port}' has no CPE: add it to PORT_CPES "
                        "in tools/release/sbom.py (`grype db search --pkg "
                        f"{port}` shows NVD's vendor and product), or to "
                        "PORT_NO_CPE with the reason")
        refs, hashes = [], []
        for res in spdx["packages"]:
            loc = res.get("downloadLocation", "")
            if res["SPDXID"].startswith("SPDXRef-resource") and loc not in (
                    "", "NONE", "NOASSERTION"):
                refs.append({"type": "distribution", "url": loc})
                hashes += [{"alg": {"SHA512": "SHA-512", "SHA256": "SHA-256",
                                    "SHA1": "SHA-1"}.get(c["algorithm"],
                                                         c["algorithm"]),
                            "content": c["checksumValue"]}
                           for c in res.get("checksums", [])]
        if pkg.get("homepage"):
            refs.append({"type": "website", "url": pkg["homepage"]})

        # The package files that are this port's: the libraries, tools and
        # plugins it installs (vcpkg's file list; Connector/C's client
        # plugins are under plugins/), found by name in the install tree.
        occurrences = []
        lists = [n for n in os.listdir(info)
                 if n.startswith(f"{port}_") and n.endswith(f"_{triplet}.list")]
        for name in lists:
            with open(os.path.join(info, name), encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    parts = line.split("/")
                    if (len(parts) < 3 or parts[1] == "debug"
                            or parts[1] not in ("bin", "lib", "plugins", "tools")
                            or line.endswith("/")):
                        continue
                    occurrences += by_name.get(parts[-1], [])

        comps.append(_component(
            f"vcpkg:{port}", port, version, purl=purl, cpe=cpe,
            license=pkg.get("licenseConcluded"),
            description=pkg.get("description"), source="vcpkg",
            occurrences=occurrences, refs=refs, hashes=hashes,
            properties=[("vcpkg-triplet", triplet)]
            + ([("vcpkg-port-version", port_version)] if port_version else [])))
    return comps


def _jit_executor_component(source_dir, files):
    """libjitexecutor: a GraalVM native image of the Polyglot Native API
    (patched, from the Graal sources), with the polyglot artifacts of
    ext/polyglot/pom.xml compiled in. None when the package has no library
    (a build without MRS script support)."""
    libs = _matching(files, r"(.*/)?libjitexecutor\.(so|dylib|dll)(\.[\d.]+)?")
    if not libs:
        return None
    boot = os.path.join(source_dir, "cmake", "bootstrap_jit_executor.cmake")
    pom = os.path.join(source_dir, "ext", "polyglot", "pom.xml")
    graal_tag = _search(boot, r'SET\(_graal_tag\s+"([^"]+)"\)', "_graal_tag")
    graal_commit = _search(boot, r'SET\(_graal_commit\s+"([0-9a-f]+)"\)',
                           "_graal_commit")
    graalvm_dir = _search(boot, r'SET\(_graalvm_dir\s+"([^"]+)"\)',
                          "_graalvm_dir")
    jdk = re.search(r"openjdk-(\d+\.\d+\.\d+)", graalvm_dir)
    if not jdk:
        raise Error(f"no JDK version in _graalvm_dir {graalvm_dir!r} ({boot})")
    jdk = jdk.group(1)
    pom_text = _read(pom)
    m = re.search(r"<graalvm\.version>([^<]+)</graalvm\.version>", pom_text)
    if not m:
        raise Error(f"no graalvm.version in {pom}")
    polyglot_version = m.group(1)
    artifacts = re.findall(
        r"<groupId>(org\.graalvm\.[\w.]+)</groupId>\s*"
        r"<artifactId>([\w.-]+)</artifactId>\s*"
        r"<version>\$\{graalvm\.version\}</version>", pom_text)
    if not artifacts:
        raise Error(f"no org.graalvm artifacts at ${{graalvm.version}} in {pom}")

    gh = "https://github.com/oracle/graal"
    children = [_component(
        "jit:polyglot-nativeapi", "polyglot-nativeapi", graal_tag,
        purl=f"pkg:github/oracle/graal@{graal_commit}",
        license="UPL-1.0", source="graal",
        description="The Polyglot Native API (org.graalvm.polyglot.nativeapi) "
                    "from the Graal sources, with ext/polyglot's patch",
        refs=[{"type": "vcs", "url": gh}],
        properties=[("commit", graal_commit)])]
    for group, artifact in artifacts:
        children.append(_component(
            f"jit:{group}:{artifact}", artifact, polyglot_version,
            purl=f"pkg:maven/{group}/{artifact}@{polyglot_version}",
            source="maven", properties=[("group", group)],
            description="Polyglot Maven artifact compiled into the image; "
                        "the artifacts it pulls in are released with it, at "
                        "the same version"))

    comp = _component(
        "graalvm", "graalvm-community", jdk,
        cpe=_cpe("oracle", "graalvm_for_jdk", jdk),
        license="GPL-2.0-only WITH Classpath-exception-2.0",
        description="libjitexecutor: a GraalVM native image built from "
                    "ext/polyglot by GraalVM Community Edition for JDK "
                    f"{jdk}, whose native-image runtime and JDK libraries it "
                    "embeds", source="graalvm", occurrences=libs,
        refs=[{"type": "vcs", "url": gh},
              {"type": "distribution",
               "url": "https://github.com/graalvm/graalvm-ce-builds/releases/"
                      f"tag/{graal_tag}"}],
        properties=[("graalvm-release", graalvm_dir)])
    comp["components"] = children
    return comp


def _vendored_components(source_dir):
    """The libraries in extra/ that are built into the package. duktape and
    googletest are there too, but only for the unit tests."""
    extra = os.path.join(source_dir, "extra")
    comps = []

    cno = [d for d in os.listdir(extra + "/libcno") if d.startswith("libcno-")]
    if len(cno) != 1:
        raise Error(f"expected one extra/libcno/libcno-<commit>, found {cno}")
    commit = cno[0][len("libcno-"):]
    pico = _component(
        "picohttpparser", "picohttpparser", None,
        purl="pkg:github/h2o/picohttpparser", license="MIT",
        source="extra", properties=[("path", f"extra/libcno/{cno[0]}/picohttpparser"),
                                    ("note", "copied into libcno; no releases")])
    comp = _component(
        "libcno", "libcno", None, purl=f"pkg:github/pyos/libcno@{commit}",
        license="MIT", source="extra",
        description="HTTP/1.1 and HTTP/2 protocol library, built into the "
                    "daemon's HTTP libraries",
        refs=[{"type": "vcs", "url": "https://github.com/pyos/libcno"}],
        properties=[("path", f"extra/libcno/{cno[0]}"), ("commit", commit),
                    ("note", "no releases: identified by its commit; "
                             "with changes of MySQL Router's and the "
                             "daemon's (core.c: frames for ended HTTP/2 "
                             "streams, an unsigned shift; hpack.c: the "
                             "integer's shift)")])
    comp["components"] = [pico]
    comps.append(comp)

    h = os.path.join(extra, "rapidjson", "include", "rapidjson", "rapidjson.h")
    version = ".".join(_search(h, rf"#define RAPIDJSON_{p}_VERSION (\d+)", p)
                       for p in ("MAJOR", "MINOR", "PATCH"))
    comps.append(_component(
        "rapidjson", "rapidjson", version,
        cpe=_cpe("tencent", "rapidjson", version), license="MIT",
        source="extra", description="Header-only JSON library, MySQL's "
                                    "patched copy (bin/jsonchecker removed)",
        refs=[{"type": "vcs", "url": "https://github.com/Tencent/rapidjson"}],
        properties=[("path", "extra/rapidjson")]))
    return comps


def _msvc_runtime_component(files):
    """The VC++ runtime DLLs InstallRequiredSystemLibraries installs next to
    the executables (cmake/packaging.cmake)."""
    dlls = _matching(files, r"bin/(vcruntime|msvcp|concrt|vccorlib)140\w*\.dll")
    if not dlls:
        return None
    redist = os.environ.get("VCToolsRedistDir", "").rstrip("/\\")
    version = os.path.basename(redist) or None
    return _component(
        "msvc-runtime", "Microsoft Visual C++ Redistributable", version,
        supplier={"name": "Microsoft Corporation"},
        description="The Visual C++ runtime DLLs the binaries are linked "
                    "against, from the build machine's Visual Studio",
        source="Visual Studio", occurrences=dlls,
        properties=[("note", "Microsoft software license; no CPE")]
        + ([] if version else [("note", "version unknown: no VCToolsRedistDir")]))


def generate(args):
    root = os.path.abspath(args.root)
    files = list(_walk_files(root))
    source = os.path.abspath(args.source_dir)

    components = _vcpkg_components(args.vcpkg_installed, args.triplet, files)
    for comp in (_jit_executor_component(source, files),
                 _msvc_runtime_component(files)):
        if comp:
            components.append(comp)
    components += _vendored_components(source)

    owned = {o["location"] for c in _all_components(components)
             for o in c.get("evidence", {}).get("occurrences", [])}
    own = [f for f in files if f not in owned and OWN_FILES.fullmatch(f)]
    unowned = [f for f in files if f not in owned and f not in own
               and _is_native(os.path.join(root, f))]
    if unowned:
        raise Error(f"{len(unowned)} native files no component accounts for: "
                    + ", ".join(unowned) + " (a bundled library the SBOM "
                    "does not know: add it to tools/release/sbom.py)")

    commit = _git(source, "rev-parse", "HEAD")
    product = _component(
        PRODUCT, PRODUCT, args.version, ctype="application", supplier=SUPPLIER,
        purl=(f"pkg:github/mariadb-corporation/rest-daemon@{commit}"
              if commit else None),
        license="GPL-2.0-only", description="MariaDB REST Daemon",
        occurrences=own, refs=[{"type": "vcs", "url": REPO_URL}],
        properties=([("commit", commit)] if commit else [])
        + [("package", os.path.basename(root))])
    # The extra linking permission in LICENSE has no SPDX identifier.
    product["licenses"][0]["license"]["acknowledgement"] = "declared"
    product["pedigree"] = {
        "ancestors": [_component(
            "mysql-router", ROUTER_FORK["name"], ROUTER_FORK["version"],
            ctype="application", supplier={"name": "Oracle Corporation"},
            purl=f"pkg:github/mysql/mysql-server@{ROUTER_FORK['commit']}",
            license="GPL-2.0-only",
            refs=[{"type": "vcs", "url": "https://github.com/mysql/mysql-server"}],
            properties=[("commit", ROUTER_FORK["commit"])])],
        "notes": "Forked from MySQL Router's MySQL REST Service plugin (the "
                 "router tree of mysql-server, with the server headers in "
                 "extra/mysql-internals) and ported to MariaDB. No upstream "
                 "sync: advisories against MySQL Router need checking one by "
                 "one, so the ancestor carries no CPE.",
    }
    _write_bom(root, args.out, product, components)


def _write_bom(root, out_rel, product, components):
    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    now = (datetime.datetime.fromtimestamp(int(epoch), datetime.timezone.utc)
           if epoch else datetime.datetime.now(datetime.timezone.utc))
    bom = {
        "$schema": f"http://cyclonedx.org/schema/bom-{SPEC_VERSION}.schema.json",
        "bomFormat": "CycloneDX",
        "specVersion": SPEC_VERSION,
        "serialNumber": f"urn:uuid:{uuid.uuid4()}",
        "version": 1,
        "metadata": {
            "timestamp": now.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "lifecycles": [{"phase": "build"}],
            "tools": {"components": [{
                "type": "application", "name": "tools/release/sbom.py",
                "supplier": SUPPLIER,
                "externalReferences": [{"type": "vcs", "url": REPO_URL}]}]},
            "supplier": SUPPLIER,
            "component": product,
        },
        "components": components,
        "dependencies": [{"ref": product["bom-ref"],
                          "dependsOn": [c["bom-ref"] for c in components]}],
    }
    out = os.path.join(root, out_rel)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        json.dump(bom, f, indent=2)
        f.write("\n")
    nested = sum(len(c.get("components", [])) for c in components)
    print(f"-- SBOM: {out_rel}: {len(components)} components "
          f"({nested} more nested)")


def _all_components(comps):
    for c in comps:
        yield c
        yield from _all_components(c.get("components", []))


def check(args):
    """Returns a list of problems (empty when the SBOM matches the package)."""
    root = os.path.abspath(args.root)
    path = os.path.join(root, SBOM_PATH)
    if not os.path.isfile(path):
        return [f"no SBOM at {SBOM_PATH}"]
    try:
        bom = _read_json(path)
    except ValueError as e:
        return [f"{SBOM_PATH} is not JSON: {e}"]

    problems = []
    if bom.get("bomFormat") != "CycloneDX" or bom.get("specVersion") != SPEC_VERSION:
        problems.append(f"not a CycloneDX {SPEC_VERSION} document")
    product = bom.get("metadata", {}).get("component", {})
    if product.get("name") != PRODUCT:
        problems.append(f"metadata.component is not {PRODUCT}")
    if args.expect_version and product.get("version") != args.expect_version:
        problems.append(f"metadata.component.version is {product.get('version')!r},"
                        f" expected {args.expect_version!r}")

    comps = [product] + bom.get("components", [])
    refs = [c.get("bom-ref") for c in _all_components(comps)]
    dupes = sorted({r for r in refs if refs.count(r) > 1})
    if dupes:
        problems.append("duplicate bom-refs: " + ", ".join(dupes))
    known = set(refs)
    for dep in bom.get("dependencies", []):
        for r in [dep.get("ref")] + dep.get("dependsOn", []):
            if r not in known:
                problems.append(f"dependency on unknown bom-ref {r!r}")
    for c in _all_components(comps):
        if not c.get("name") or not c.get("bom-ref"):
            problems.append(f"component without name or bom-ref: {c}")
    # A top-level component has a version, unless the SBOM says why not.
    for c in comps:
        notes = [p for p in c.get("properties", []) if p["name"] == PROP + "note"]
        if not c.get("version") and not notes:
            problems.append(f"{c.get('bom-ref')}: no version")

    files = [f for f in _walk_files(root) if f != SBOM_PATH]
    fileset = set(files)
    owned = set()
    for c in _all_components(comps):
        for o in c.get("evidence", {}).get("occurrences", []):
            loc = o.get("location", "")
            owned.add(loc)
            if loc not in fileset:
                problems.append(f"{c['bom-ref']}: {loc} is not in the package")
    unowned = [f for f in files
               if f not in owned and _is_native(os.path.join(root, f))]
    if unowned:
        problems.append(f"{len(unowned)} native files no component accounts "
                        "for: " + ", ".join(unowned[:10])
                        + (" ..." if len(unowned) > 10 else ""))
    return problems


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("generate", help="write the SBOM into an install tree")
    g.add_argument("--root", required=True, help="the install tree")
    g.add_argument("--out", default=SBOM_PATH, help="path in the tree")
    g.add_argument("--version", required=True, help="mariadb-restd version")
    g.add_argument("--source-dir", required=True, help="the repository checkout")
    g.add_argument("--vcpkg-installed", required=True,
                   help="vcpkg_installed directory of the build")
    g.add_argument("--triplet", required=True, help="vcpkg target triplet")

    c = sub.add_parser("check", help="check a package's SBOM against it")
    c.add_argument("root", help="the unpacked package")
    c.add_argument("--expect-version")

    args = ap.parse_args()
    try:
        if args.cmd == "generate":
            generate(args)
            return 0
        problems = check(args)
    except Error as e:
        print(f"sbom.py: {e}", file=sys.stderr)
        return 1
    for p in problems:
        print(p)
    if not problems:
        print("SBOM matches the package")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
