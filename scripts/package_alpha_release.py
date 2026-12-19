"""Package a verified offline bundle into a compact runtime ZIP and sibling GPL source ZIP.

The runtime ZIP ships the verified executable payload, notices, Start-Vertex.cmd,
Install-Vertex.cmd (sets Windows AppContainer ACLs without admin rights), and
Verify-Package.cmd. The matching source kit and dependency source inputs ship as
a sibling `-source.zip` archive so end-user downloads stay compact.
This command neither installs nor publishes the release.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import tempfile
import zipfile

import stage_offline_bundle as bundle_tools


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def package(bundle: Path, output: Path, build_id: str, source_commit: str) -> Path:
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.-]{0,79}", build_id):
        raise ValueError("build ID must contain only letters, digits, dots and hyphens")
    if not re.fullmatch(r"[0-9a-f]{40}", source_commit):
        raise ValueError("source commit must be a full lowercase Git SHA")
    bundle_tools.verify_bundle(bundle)
    manifest = json.loads((bundle / "offline-bundle-manifest.json").read_text(encoding="utf-8"))
    if not manifest.get("dependency_source_kit"):
        raise ValueError("alpha requires the matching dependency source kit")
    guide = bundle / "source-kit/docs/alpha-testing.md"
    if not guide.is_file():
        raise ValueError("alpha tester guide must be part of the verified source kit")
    installer_script = bundle / "install-offline-bundle.ps1"
    if not installer_script.is_file():
        raise ValueError("install-offline-bundle.ps1 must be part of the verified offline bundle")
    name = f"Vertex-{build_id}-windows-x64"
    source_name = f"{name}-source"
    output.mkdir(parents=True, exist_ok=True)
    archive_path = output / (name + ".zip")
    checksum_path = output / (name + ".zip.sha256")
    source_archive_path = output / (source_name + ".zip")
    source_checksum_path = output / (source_name + ".zip.sha256")
    if any(p.exists() for p in (archive_path, checksum_path, source_archive_path, source_checksum_path)):
        raise ValueError("release output already exists; choose a new build ID or output directory")
    launcher = ('@echo off\r\nsetlocal\r\n'
                'set "QT_PLUGIN_PATH="\r\nset "QT_QPA_PLATFORM_PLUGIN_PATH="\r\n'
                'set "QML_IMPORT_PATH="\r\nset "QML2_IMPORT_PATH="\r\n'
                'set "PATH=%SystemRoot%\\System32;%SystemRoot%"\r\n'
                'start "" /D "%~dp0payload\\bin" "%~dp0payload\\bin\\vertex.exe" %*\r\n')
    install_cmd = (
        '@echo off\r\nsetlocal\r\n'
        'set "TARGET=%LOCALAPPDATA%\\Vertex"\r\n'
        'if not "%~1"=="" set "TARGET=%~1"\r\n'
        ':strip_slash\r\n'
        'if "%TARGET:~-1%"=="\\" (\r\n'
        '  if not "%TARGET:~1%"==":\\" (\r\n'
        '    set "TARGET=%TARGET:~0,-1%"\r\n'
        '    goto strip_slash\r\n'
        '  )\r\n'
        ')\r\n'
        'set "ACTION=Install"\r\n'
        'if exist "%TARGET%\\runtime-manifest.json" set "ACTION=Repair"\r\n'
        '"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe" -NoProfile -ExecutionPolicy Bypass '
        '-File "%~dp0payload\\install-offline-bundle.ps1" '
        '-InstallRoot "%TARGET%" -Action %ACTION% -ManifestName runtime-manifest.json\r\n'
        'if errorlevel 1 (\r\n'
        '  echo Vertex installation failed.\r\n'
        '  pause\r\n'
        '  exit /b 1\r\n'
        ')\r\n'
        'echo.\r\n'
        'echo Vertex installed to "%TARGET%".\r\n'
        'echo Run "%TARGET%\\bin\\vertex.exe" for full sandboxed PDF, DXF, IFC, OCR, and Pinc imports.\r\n'
        'pause\r\n'
    )
    verify = ('@echo off\r\n'
              '"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass '
              '-File "%~dp0payload\\verify-offline-bundle.ps1" -Root "%~dp0payload" '
              '-ManifestName runtime-manifest.json\r\n'
              'if errorlevel 1 (echo Package verification failed.) else (echo Package verification passed.)\r\n'
              'pause\r\n')
    feedback = (f'Vertex feedback\nBuild ID: {build_id}\nSource commit: {source_commit}\n'
                'Windows version (Settings > System > About):\n'
                'Steps to reproduce:\n  1.\n  2.\n  3.\n'
                'Expected result:\nActual result:\nHow often (always / sometimes / once):\n'
                'Screenshot (optional):\nProject file (optional):\n\n'
                'Send one report per issue through the channel provided by the project owner.\n'
                'Remove personal or client data from attachments before sharing.\n')
    extras = {"Start-Vertex.cmd": launcher.encode("utf-8"),
              "Install-Vertex.cmd": install_cmd.encode("utf-8"),
              "Verify-Package.cmd": verify.encode("utf-8"),
              "START-HERE.txt": guide.read_bytes(), "FEEDBACK.txt": feedback.encode("utf-8")}
    files = [("payload/" + row["path"], bundle / row["path"])
             for row in manifest["files"] if row.get("install") is True]
    files.extend(("payload/" + path, bundle / path)
                 for path in ("runtime-manifest.json", "verify-offline-bundle.ps1", "install-offline-bundle.ps1"))
    # Stage both archives and checksum files inside a temporary directory in
    # output, then publish all four files together after CRC verification.
    with tempfile.TemporaryDirectory(prefix=".vertex-pkg-", dir=output) as stage_name:
        stage = Path(stage_name)
        staged_source = stage / source_archive_path.name
        staged_archive = stage / archive_path.name
        staged_checksum = stage / checksum_path.name
        staged_source_checksum = stage / source_checksum_path.name
        with zipfile.ZipFile(staged_source, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for row in manifest["files"]:
                archive.write(bundle / row["path"], row["path"])
            archive.write(bundle / "offline-bundle-manifest.json", "offline-bundle-manifest.json")
        source_meta = {
            "filename": source_archive_path.name,
            "sha256": digest(staged_source),
            "size": staged_source.stat().st_size,
        }
        _write_archive(staged_archive, name, build_id, source_commit, files, extras, source_meta)
        # Recheck the input after compression, then CRC-check both archives.
        bundle_tools.verify_bundle(bundle)
        for built in (staged_archive, staged_source):
            with zipfile.ZipFile(built) as archive:
                bad = archive.testzip()
                if bad:
                    raise ValueError(f"archive CRC failed ({built.name}): {bad}")
        with staged_checksum.open("x", encoding="ascii") as stream:
            stream.write(f"{digest(staged_archive)}  {archive_path.name}\n")
        with staged_source_checksum.open("x", encoding="ascii") as stream:
            stream.write(f"{source_meta['sha256']}  {source_archive_path.name}\n")
        if any(p.exists() for p in (archive_path, checksum_path, source_archive_path, source_checksum_path)):
            raise ValueError("release output already exists; choose a new build ID or output directory")
        for src_file, dst_file in (
            (staged_source, source_archive_path),
            (staged_archive, archive_path),
            (staged_checksum, checksum_path),
            (staged_source_checksum, source_checksum_path),
        ):
            shutil.move(str(src_file), str(dst_file))
    return archive_path


def _write_archive(archive_path, name, build_id, source_commit, files, extras, source_meta):
    records = [{"path": path, "sha256": digest(source), "size": source.stat().st_size}
               for path, source in files]
    records.extend({"path": path, "sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
                   for path, data in extras.items())
    release = {"schema_version": 2, "build_id": build_id, "source_commit": source_commit,
               "platform": "windows-x64", "channel": "alpha", "signed": False,
               "production_qualified": False, "clean_machine_qualified": False,
               "source_archive": source_meta,
               "files": sorted(records, key=lambda row: row["path"]),
               "boundary": "Windows x64 package. Run Install-Vertex.cmd for protected local sandboxed imports. Matching source and dependency inputs ship in the sibling -source.zip archive."}
    extras["alpha-release.json"] = (json.dumps(release, indent=2, sort_keys=True) + "\n").encode("utf-8")
    # Exclusive creation prevents accidental replacement of a delivered build.
    with zipfile.ZipFile(archive_path, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for path, source in sorted(files):
            archive.write(source, name + "/" + path,
                          compress_type=zipfile.ZIP_STORED if path.endswith(".zip") else zipfile.ZIP_DEFLATED)
        for path, data in sorted(extras.items()):
            info = zipfile.ZipInfo(name + "/" + path, date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            archive.writestr(info, data)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--build-id", required=True)
    parser.add_argument("--source-commit", required=True)
    args = parser.parse_args()
    print(package(args.bundle, args.output, args.build_id, args.source_commit))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
