#!/usr/bin/env python3
"""Collect the exact Ubuntu source packages named by an AppImage build."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
from pathlib import Path
import shlex
import subprocess

SOURCE_BUDGET = 2 * 1024**3


def source_result(apt, package):
    return subprocess.run([*apt, "--print-uris", "--only-source", "source", package],
                          text=True, capture_output=True, timeout=90)


def sources_from_manifest(manifest):
    with manifest.open() as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    return sorted({f"{row['source_package']}={row['source_version']}"
                   for row in rows if row["origin"] == "ubuntu"}), [
                       row["file"] for row in rows if row["origin"] == "unresolved"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("sources_list", type=Path, help="APT sources list with signed deb-src indexes")
    parser.add_argument("output", type=Path)
    parser.add_argument("--additional-manifest", type=Path, action="append", default=[],
                        help="include another manifest, such as the static runtime link inputs")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    packages = set()
    unresolved = []
    for manifest in (args.manifest, *args.additional_manifest):
        sources, gaps = sources_from_manifest(manifest)
        packages.update(sources)
        unresolved.extend(gaps)
    packages = sorted(packages)
    if not packages:
        raise ValueError("source manifest contains no Ubuntu packages")
    apt = ["apt-get", "-o", f"Dir::Etc::sourcelist={args.sources_list.resolve()}", "-o",
           "Dir::Etc::sourceparts=-", "-o", "Acquire::Retries=2"]
    results = []
    archive_bytes = 0
    with ThreadPoolExecutor(max_workers=4) as executor:
        for package, query in zip(packages, executor.map(lambda name: source_result(apt, name), packages)):
            files = [shlex.split(line) for line in query.stdout.splitlines() if line.startswith("'")]
            if query.returncode or not files:
                results.append((package, [], query.stderr.strip() or "exact version absent from APT"))
            else:
                results.append((package, files, ""))
                archive_bytes += sum(int(row[2]) for row in files)
    if archive_bytes > SOURCE_BUDGET:
        raise ValueError(f"source downloads require {archive_bytes:,} bytes, over the 2 GiB budget")

    problems = [f"{file}: unowned ELF" for file in unresolved]
    verified = 0
    with (args.output / "ubuntu-source-files.tsv").open("w") as report:
        report.write("source\tfile\tbytes\tapt_checksum\turl\n")
        for package, files, error in results:
            if error:
                problems.append(f"{package}: {error.replace(chr(10), ' ')}")
                continue
            for url, filename, size, checksum, *_ in files:
                report.write(f"{package}\t{filename}\t{size}\t{checksum}\t{url}\n")
            # Keep the exact Debian epoch in the manifest. GitHub artifact
            # paths reject colons, including those in Debian version epochs.
            destination = args.output / package.replace(":", "%3A")
            destination.mkdir()
            downloaded = subprocess.run([*apt, "--download-only", "--only-source", "source", package],
                                        cwd=destination, text=True, capture_output=True, timeout=180)
            if downloaded.returncode or any(
                    not (destination / row[1]).is_file() or (destination / row[1]).stat().st_size != int(row[2])
                    for row in files):
                problems.append(f"{package}: {downloaded.stderr.strip() or 'source archive missing or truncated'}")
            else:
                verified += 1
    (args.output / "source-gaps.txt").write_text("".join(problem + "\n" for problem in problems))
    print(f"Retrieved {verified}/{len(packages)} exact Ubuntu source packages ({archive_bytes:,} planned bytes)")
    if problems:
        print("\n".join(problems))


if __name__ == "__main__":
    main()
