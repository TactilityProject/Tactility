import subprocess
from datetime import datetime, UTC
import os
import sys
from dataclasses import dataclass, asdict
import json
import hashlib
import shutil
import tarfile
import zipfile

VERBOSE = False
DEVICES_FOLDER = "Devices"

@dataclass
class IndexEntry:
    id: str
    name: str
    vendor: str
    incubating: bool
    warningMessage: str
    infoMessage: str

@dataclass
class Manifest:
    name: str
    version: str
    new_install_prompt_erase: str
    funding_url: str
    builds: list

@dataclass
class ManifestBuild:
    chipFamily: str
    parts: list

@dataclass
class ManifestBuildPart:
    path: str
    offset: int

@dataclass
class OtaManifest:
    version: str
    gitCommit: str
    created: int
    file: str
    size: int
    layoutId: str
    sha256: str

@dataclass
class ArchiveManifest:
    """A build for a computer: one zip, with no flashing"""
    name: str
    version: str
    gitCommit: str
    created: int
    file: str
    size: int
    sha256: str

@dataclass
class DeviceIndex:
    version: str
    created: str
    gitCommit: str
    devices: list

shell_color_red = "\033[91m"
shell_color_orange = "\033[93m"
shell_color_reset = "\033[m"

def print_warning(message):
    print(f"{shell_color_orange}WARNING: {message}{shell_color_reset}")

def print_error(message):
    print(f"{shell_color_red}ERROR: {message}{shell_color_reset}")

def print_help():
    print("Usage: python generate-firmware-files.py [inPath] [outPath] [version]")
    print("     inPath   path with the extracted release files")
    print("     outPath  path where the CDN files will become available")
    print("     version  technical version name (e.g. 1.2.0)")
    print("Options:")
    print("  --verbose                      Show extra console output")

def exit_with_error(message):
    print_error(message)
    sys.exit(1)

def read_properties_file(path):
    properties = {}
    with open(path, "r") as file:
        for line in file:
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            key, sep, value = line.partition("=")
            if not sep:
                continue
            properties[key.strip()] = value.strip()
    return properties

def get_property_or_none(properties: dict, group: str, key: str):
    return properties.get(f"{group}.{key}")

def get_boolean_property_or_false(properties: dict, group: str, key: str):
    return properties.get(f"{group}.{key}") == "true"

def get_property_or_exit(properties: dict, group: str, key: str):
    full_key = f"{group}.{key}"
    if full_key not in properties:
        exit_with_error(f"Device properties does not contain key: {full_key}")
    return properties[full_key]

def read_device_properties(device_id):
    mapping_file_path = os.path.join(DEVICES_FOLDER, device_id, "device.properties")
    if not os.path.isfile(mapping_file_path):
        exit_with_error(f"Mapping file not found: {mapping_file_path}")
    return read_properties_file(mapping_file_path)

def to_manifest_chip_name(name):
    if name == "esp32":
        return "ESP32"
    elif name == "esp32s2":
        return "ESP32-S2"
    elif name == "esp32s3":
        return "ESP32-S3"
    elif name == "esp32c2":
        return "ESP32-C2"
    elif name == "esp32c3":
        return "ESP32-C3"
    elif name == "esp32c5":
        return "ESP32-C5"
    elif name == "esp32c6":
        return "ESP32-C6"
    elif name == "esp32c61":
        return "ESP32-C61"
    elif name == "esp32h2":
        return "ESP32-H2"
    elif name == "esp32h4":
        return "ESP32-H4"
    elif name == "esp32p4":
        return "ESP32-P4"
    elif name == "esp32s31":
        return "ESP32-S31"
    else:
        exit_with_error(f"to_manifest_chip_name() doesn't support {name} yet")
        return ""


def process_device(in_path: str, out_path: str, device_directory: str, device_id: str, device_properties: dict, version: str):
    in_device_path = os.path.join(in_path, device_directory)
    in_device_binaries_path = os.path.join(in_device_path, "Binaries")
    if not os.path.isdir(in_device_binaries_path):
        exit_with_error(f"Could not find directory {in_device_binaries_path}")
    flasher_args_path = os.path.join(in_device_binaries_path, "flasher_args.json")
    if not os.path.isfile(flasher_args_path):
        exit_with_error(f"Could not find flasher arguments path {flasher_args_path}")
    build_info = read_build_info(in_device_binaries_path)
    with open(flasher_args_path) as json_data:
        flasher_args = json.load(json_data)
        flash_files = flasher_args["flash_files"]
        device_vendor = get_property_or_exit(device_properties, "general", "vendor")
        device_name = get_property_or_exit(device_properties, "general", "name")
        manifest = Manifest(
            name=f"Tactility for {device_vendor} {device_name}",
            version=version,
            new_install_prompt_erase="true",
            funding_url="https://github.com/sponsors/TactilityProject",
            builds=[
                ManifestBuild(
                    chipFamily=to_manifest_chip_name(flasher_args["extra_esptool_args"]["chip"]),
                    parts=[]
                )
            ]
        )
        for offset in flash_files:
            flash_file_entry = flash_files[offset]
            in_flash_file_path = os.path.join(in_device_binaries_path, flash_file_entry)
            out_flash_file_name = get_build_file_name(device_id, build_info, flash_file_entry)
            out_flash_file_path = os.path.join(out_path, out_flash_file_name)
            if VERBOSE:
                print(f"Copying {in_flash_file_path} -> {out_flash_file_path}")
            shutil.copy(in_flash_file_path, out_flash_file_path)
            manifest.builds[0].parts.append(
                ManifestBuildPart(
                    path=out_flash_file_name,
                    offset=int(offset, 16)
                )
            )
        json_manifest_path = os.path.join(out_path, f"{device_id}.json")
        with open(json_manifest_path, 'w') as json_manifest_file:
            json.dump(asdict(manifest), json_manifest_file, indent=2)
        write_ota_manifest(in_device_binaries_path, out_path, device_id, flasher_args, build_info, version)


def read_partition_table_md5(partition_table_path: str) -> str:
    """The MD5 that an ESP-IDF partition table stores of its own entries, which the device compares with its own table"""
    with open(partition_table_path, "rb") as partition_table_file:
        data = partition_table_file.read()
    for offset in range(0, len(data) - 31, 32):
        entry = data[offset:offset + 32]
        if entry[0:2] == b"\xeb\xeb":
            return entry[16:32].hex()
        if entry[0:2] == b"\xff\xff":
            break
    exit_with_error(f"The partition table has no MD5: {partition_table_path}")
    return ""

def read_build_info(in_device_binaries_path: str) -> dict:
    build_info_path = os.path.join(in_device_binaries_path, "build_info.json")
    if not os.path.isfile(build_info_path):
        exit_with_error(f"Could not find build info {build_info_path}")
    with open(build_info_path) as build_info_file:
        return json.load(build_info_file)

def get_build_file_name(device_id: str, build_info: dict, file: str) -> str:
    """Every build has file names of its own, so a manifest that was read before the next publish still refers to the files of its own build"""
    build_id = build_info["gitCommit"][:12] or str(build_info["created"])
    return f"{device_id}-{build_id}-{os.path.basename(file)}"

def get_sha256(path: str) -> str:
    with open(path, "rb") as file:
        return hashlib.sha256(file.read()).hexdigest()

def write_ota_manifest(in_device_binaries_path: str, out_path: str, device_id: str, flasher_args: dict, build_info: dict, version: str):
    """The OTA manifest tells a device which app image of this build it can download to update itself"""
    app_file = flasher_args["app"]["file"]
    app_file_path = os.path.join(in_device_binaries_path, app_file)
    ota_manifest = OtaManifest(
        version=version,
        gitCommit=build_info["gitCommit"],
        created=build_info["created"],
        file=get_build_file_name(device_id, build_info, app_file),
        size=os.path.getsize(app_file_path),
        layoutId=read_partition_table_md5(os.path.join(in_device_binaries_path, flasher_args["partition-table"]["file"])),
        sha256=get_sha256(app_file_path)
    )
    with open(os.path.join(out_path, f"{device_id}-ota.json"), 'w') as ota_manifest_file:
        json.dump(asdict(ota_manifest), ota_manifest_file, indent=2)


# The builds for computers that update themselves: the executable is published next to the zip, with an OTA manifest
SELF_UPDATING_ARCHIVE_ARTIFACTS = {"LinuxDesktop-"}
# The path of the executable in the zip, below its top folder
EXECUTABLE_NAME = "Tactility"

# The builds for computers: artifact name prefix -> (device id prefix, display name)
ARCHIVE_ARTIFACTS = {
    "Simulator-": ("simulator-", "Tactility Simulator"),
    "LinuxDesktop-": ("linux-desktop-", "Tactility for Linux"),
}

def is_executable(file_name: str) -> bool:
    return file_name == "Tactility" or file_name.endswith(".sh")

def write_zip_entry(archive: zipfile.ZipFile, name: str, data: bytes, executable: bool):
    """Artifacts of GitHub drop file permissions, so the executables are marked again"""
    info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o755 if executable else 0o644) << 16
    archive.writestr(info, data)

def write_zip_directory(archive: zipfile.ZipFile, name: str):
    info = zipfile.ZipInfo(f"{name}/", date_time=(1980, 1, 1, 0, 0, 0))
    info.external_attr = (0o40755 << 16) | 0x10
    archive.writestr(info, b"")

def create_archive(in_artifact_path: str, archive_path: str, root_name: str):
    """Zips an artifact folder, or the tarball inside it, into a single folder named root_name"""
    with zipfile.ZipFile(archive_path, "w") as archive:
        tarballs = [name for name in os.listdir(in_artifact_path) if name.endswith(".tar.gz")]
        if tarballs:
            with tarfile.open(os.path.join(in_artifact_path, tarballs[0])) as tarball:
                members = [member for member in tarball.getmembers() if "/" in member.name]
                for member in sorted(members, key=lambda member: member.name):
                    # The tarball has its own top folder
                    relative = member.name.split("/", 1)[1]
                    if member.isdir():
                        write_zip_directory(archive, f"{root_name}/{relative}")
                    elif member.isfile():
                        write_zip_entry(archive, f"{root_name}/{relative}", tarball.extractfile(member).read(), member.mode & 0o100 != 0)
            return
        for directory, directory_names, file_names in os.walk(in_artifact_path):
            directory_names.sort()
            for file_name in sorted(file_names):
                file_path = os.path.join(directory, file_name)
                with open(file_path, "rb") as file:
                    relative = os.path.relpath(file_path, in_artifact_path)
                    write_zip_entry(archive, f"{root_name}/{relative}", file.read(), is_executable(file_name))
            # An empty folder (e.g. data/) is kept
            for directory_name in directory_names:
                if not os.listdir(os.path.join(directory, directory_name)):
                    relative = os.path.relpath(os.path.join(directory, directory_name), in_artifact_path)
                    write_zip_directory(archive, f"{root_name}/{relative}")

def process_archive(in_path: str, out_path: str, artifact_directory: str, artifact_prefix: str, version: str, git_commit: str):
    """The manifest <device id>.json of a build for a computer, with the zip that it refers to, e.g. simulator-linux-x86_64"""
    device_prefix, display_name = ARCHIVE_ARTIFACTS[artifact_prefix]
    platform = artifact_directory.removeprefix(artifact_prefix)
    device_id = f"{device_prefix}{platform}"
    # The build of a pull request is of a merge commit, which the build info has and the checkout doesn't
    created = int(datetime.now(UTC).timestamp())
    build_info_path = os.path.join(in_path, artifact_directory, "build_info.json")
    if os.path.isfile(build_info_path):
        build_info = read_build_info(os.path.join(in_path, artifact_directory))
        git_commit = build_info["gitCommit"]
        created = build_info["created"]
    # Named like the firmware files, so that the uploader keeps the files of older builds apart and cleans them up
    file_name = f"{device_id}-{git_commit[:12]}-Tactility.zip"
    archive_path = os.path.join(out_path, file_name)
    create_archive(os.path.join(in_path, artifact_directory), archive_path, f"Tactility-{device_id}")
    with open(archive_path, "rb") as archive:
        sha256 = hashlib.sha256(archive.read()).hexdigest()
    manifest = ArchiveManifest(
        name=f"{display_name} ({platform.replace('-', ' ')})",
        version=version,
        gitCommit=git_commit,
        created=created,
        file=file_name,
        size=os.path.getsize(archive_path),
        sha256=sha256
    )
    with open(os.path.join(out_path, f"{device_id}.json"), "w") as manifest_file:
        json.dump(asdict(manifest), manifest_file, indent=2)
    if artifact_prefix in SELF_UPDATING_ARCHIVE_ARTIFACTS:
        write_executable_ota_manifest(archive_path, out_path, device_id, f"Tactility-{device_id}", version, git_commit, manifest.created)

def write_executable_ota_manifest(archive_path: str, out_path: str, device_id: str, root_name: str, version: str, git_commit: str, created: int):
    """The OTA manifest <device id>-ota.json of a build for a computer, with the executable that replaces the installed one"""
    with zipfile.ZipFile(archive_path) as archive:
        executable = archive.read(f"{root_name}/{EXECUTABLE_NAME}")
    file_name = f"{device_id}-{git_commit[:12]}-{EXECUTABLE_NAME}"
    with open(os.path.join(out_path, file_name), "wb") as executable_file:
        executable_file.write(executable)
    ota_manifest = OtaManifest(
        version=version,
        gitCommit=git_commit,
        created=created,
        file=file_name,
        size=len(executable),
        # A computer has no partition table
        layoutId="",
        sha256=hashlib.sha256(executable).hexdigest()
    )
    with open(os.path.join(out_path, f"{device_id}-ota.json"), "w") as ota_manifest_file:
        json.dump(asdict(ota_manifest), ota_manifest_file, indent=2)

def get_git_commit_hash():
    return subprocess.check_output(['git', 'rev-parse', 'HEAD']).decode('ascii').strip()

def main(in_path: str, out_path: str, version: str):
    if not os.path.exists(in_path):
        exit_with_error(f"Input path not found: {in_path}")
    if os.path.exists(out_path):
        shutil.rmtree(out_path)
    os.mkdir(out_path)
    artifact_directories = os.listdir(in_path)
    device_index = DeviceIndex(
        version=version,
        created=datetime.now(UTC).strftime('%Y-%m-%dT%H:%M:%S'),
        gitCommit=get_git_commit_hash(),
        devices=[]
    )
    git_commit = get_git_commit_hash()
    for artifact_directory in artifact_directories:
        archive_prefix = next((prefix for prefix in ARCHIVE_ARTIFACTS if artifact_directory.startswith(prefix)), None)
        if archive_prefix is not None:
            process_archive(in_path, out_path, artifact_directory, archive_prefix, version, git_commit)
            continue
        # Only Tactility-<device> artifacts are firmwares: SDK, tools and tt artifacts are published elsewhere
        if artifact_directory.endswith("-symbols") or artifact_directory.endswith(".bin") or not artifact_directory.startswith("Tactility-"):
            continue
        device_id = artifact_directory.removeprefix("Tactility-")
        if not device_id:
            exit_with_error(f"Cannot derive device id from directory: {artifact_directory}")
        device_properties = read_device_properties(device_id)
        process_device(in_path, out_path, artifact_directory, device_id, device_properties, version)
        warning_message = get_property_or_none(device_properties, "cdn", "warningMessage")
        info_message = get_property_or_none(device_properties, "cdn", "infoMessage")
        incubating = get_boolean_property_or_false(device_properties, "general", "incubating")
        device_names = get_property_or_exit(device_properties, "general", "name").split(',')
        for device_name in device_names:
            device_index.devices.append(asdict(IndexEntry(
                id=device_id,
                name=device_name.strip(),
                vendor=get_property_or_exit(device_properties, "general", "vendor"),
                incubating=incubating,
                warningMessage=warning_message,
                infoMessage=info_message
            )))
    if not device_index.devices:
        exit_with_error(f"No firmware artifacts found in {in_path}")
    index_file_path = os.path.join(out_path, "index.json")
    with open(index_file_path, "w") as index_file:
        json.dump(asdict(device_index), index_file, indent=2)

if __name__ == "__main__":
    print("Tactility CDN File Generator")
    if "--help" in sys.argv:
        print_help()
        sys.exit()
    # Argument validation
    if len(sys.argv) < 4:
        print_help()
        sys.exit(1)
    if "--verbose" in sys.argv:
        VERBOSE = True
        sys.argv.remove("--verbose")
    main(in_path=sys.argv[1], out_path=sys.argv[2], version=sys.argv[3])
