import json
import os
import re
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
import boto3
from botocore.config import Config

BUCKET = "tactility"
DEFAULT_KEEP_BUILDS = 2
UPLOAD_THREADS = 16

SHELL_COLOR_RED = "\033[91m"
SHELL_COLOR_ORANGE = "\033[93m"
SHELL_COLOR_RESET = "\033[m"

def print_warning(message):
    print(f"{SHELL_COLOR_ORANGE}WARNING: {message}{SHELL_COLOR_RESET}")

def print_error(message):
    print(f"{SHELL_COLOR_RED}ERROR: {message}{SHELL_COLOR_RESET}")

def print_help():
    print("Usage: python upload-firmware-files.py [path] [version] [cloudflareAccountId] [cloudflareTokenName] [cloudflareTokenValue]")
    print("")
    print("Options:")
    print("  --index-only                   Upload only index.json")
    print(f"  --keep-builds N                Keep the files of the N newest builds per device (default {DEFAULT_KEEP_BUILDS})")
    print("  --no-cleanup                   Don't delete the files of older builds")

def exit_with_error(message):
    print_error(message)
    sys.exit(1)

def get_upload_args(file_name: str):
    """The manifests change with every build and are small, so the CDN only keeps them for a minute"""
    if file_name.endswith(".json"):
        return {"CacheControl": "public, max-age=60"}
    return {}

def parse_build_file(device_id: str, file_name: str):
    """
    @return (build id, image name) of a file named <device>-<build id>-<name>, or ("", name) for <device>-<name>, or None for another device's file.
    A build id is a commit hash or a timestamp, so the files of a device whose id starts with this device's id don't match.
    """
    prefix = f"{device_id}-"
    if not file_name.startswith(prefix):
        return None
    match = re.match(r"^([0-9a-f]{12}|[0-9]+)-(.+)$", file_name[len(prefix):])
    if match:
        return match.group(1), match.group(2)
    return "", file_name[len(prefix):]

def select_obsolete(objects: list, device_id: str, current_files: set, keep: int) -> list:
    """
    The files of a device that can be deleted. Every build has files named <device>-<build id>-<name>.
    Builds are kept or deleted as a whole, so a kept build never misses a file that its manifest refers to.
    @param objects (key, last modified) of the files in the channel's folder, keys without the folder
    @param current_files the files that the new manifests refer to, which are always kept
    @param keep the builds to keep, including the current one
    @return the keys to delete: the files of the builds beyond the newest `keep` complete ones. The files named <device>-<name>,
    without a build id, count as a build too. An incomplete build is an upload that failed before its manifests, so no device
    refers to it, but when fewer complete builds than `keep` exist, e.g. after the images of a build changed, the newest
    incomplete ones are kept instead.
    """
    current = [parse_build_file(device_id, name) for name in current_files]
    if not current or any(parsed is None for parsed in current):
        return []
    current_builds = {build for build, _ in current}
    image_names = {image for _, image in current}
    builds = {}
    for key, modified in objects:
        parsed = parse_build_file(device_id, key)
        if parsed is None or parsed[1].endswith(".json") or parsed[0] in current_builds:
            continue
        # Without a build id, a name can also be a file of a device whose id starts with this one
        if parsed[0] == "" and parsed[1] not in image_names:
            continue
        build = builds.setdefault(parsed[0], {"images": set(), "keys": [], "modified": modified})
        # Images that the current build no longer has are deleted with their build, but don't count for completeness
        if parsed[1] in image_names:
            build["images"].add(parsed[1])
        build["keys"].append(key)
        build["modified"] = max(build["modified"], modified)
    by_age = sorted(builds.values(), key=lambda build: build["modified"], reverse=True)
    complete = [build for build in by_age if build["images"] == image_names]
    incomplete = [build for build in by_age if build["images"] != image_names]
    kept_count = max(keep - 1, 0)
    kept = complete[:kept_count]
    kept += incomplete[:kept_count - len(kept)]
    kept_ids = {id(build) for build in kept}
    return sorted(key for build in by_age if id(build) not in kept_ids for key in build["keys"])

def list_objects(s3, folder: str) -> list:
    """@return (key, last modified) of the files in the folder, keys without the folder"""
    objects = []
    for page in s3.get_paginator("list_objects_v2").paginate(Bucket=BUCKET, Prefix=folder):
        objects.extend((item["Key"][len(folder):], item["LastModified"]) for item in page.get("Contents", []))
    return objects

def get_current_files(path: str, device_id: str) -> set:
    """The files that the new manifests of a device refer to: an archive with the executable of its OTA manifest if it has one,
    or the OTA manifest and installer manifest of a firmware"""
    with open(os.path.join(path, f"{device_id}.json")) as manifest_file:
        manifest = json.load(manifest_file)
    ota_manifest_path = os.path.join(path, f"{device_id}-ota.json")
    if "file" in manifest:
        files = {manifest["file"]}
        if os.path.exists(ota_manifest_path):
            with open(ota_manifest_path) as ota_manifest_file:
                files.add(json.load(ota_manifest_file)["file"])
        return files
    with open(ota_manifest_path) as ota_manifest_file:
        files = {json.load(ota_manifest_file)["file"]}
    for build in manifest["builds"]:
        files.update(part["path"] for part in build["parts"])
    return files

def clean_up(s3, path: str, version: str, keep: int):
    """Deletes the files of older builds. A failure is only reported, as the upload succeeded already."""
    folder = f"firmware/{version}/"
    try:
        objects = list_objects(s3, folder)
        obsolete = []
        for file_name in sorted(os.listdir(path)):
            # The manifest of every device is <device id>.json
            if not file_name.endswith(".json") or file_name.endswith("-ota.json") or file_name == "index.json":
                continue
            device_id = file_name.removesuffix(".json")
            obsolete.extend(select_obsolete(objects, device_id, get_current_files(path, device_id), keep))
        deleted = 0
        for start in range(0, len(obsolete), 1000):
            batch = obsolete[start:start + 1000]
            for key in batch:
                print(f"Deleting {folder}{key}")
            response = s3.delete_objects(Bucket=BUCKET, Delete={"Objects": [{"Key": f"{folder}{key}"} for key in batch], "Quiet": True})
            # A failed object is reported in the response, not raised
            errors = response.get("Errors", [])
            for error in errors:
                print_warning(f"Failed to delete {error.get('Key')}: {error.get('Code')} {error.get('Message')}")
            deleted += len(batch) - len(errors)
        print(f"Deleted {deleted}/{len(obsolete)} files of older builds")
    except Exception as e:
        print_warning(f"Failed to delete the files of older builds: {str(e)}")

def upload_file(s3, path: str, version: str, file_name: str):
    s3.upload_file(os.path.join(path, file_name), BUCKET, f"firmware/{version}/{file_name}", ExtraArgs=get_upload_args(file_name))

def main(path: str, version: str, cloudflare_account_id, cloudflare_token_name: str, cloudflare_token_value: str, index_only: bool, keep_builds: int, cleanup: bool):
    if not os.path.exists(path):
        exit_with_error(f"Path not found: {path}")
    s3 = boto3.client(
        service_name="s3",
        endpoint_url=f"https://{cloudflare_account_id}.r2.cloudflarestorage.com",
        aws_access_key_id=cloudflare_token_name,
        aws_secret_access_key=cloudflare_token_value,
        region_name="auto",
        config=Config(max_pool_connections=UPLOAD_THREADS)
    )
    file_names = sorted(os.listdir(path))
    if index_only:
        file_names = [name for name in file_names if name == "index.json"]
    # Only the manifests are replaced. The other files have the build in their name, so an existing file is from the same build.
    try:
        existing = {key for key, _ in list_objects(s3, f"firmware/{version}/")} if not index_only else set()
    except Exception as e:
        exit_with_error(f"Failed to list the existing files: {str(e)}")
    counter = 0
    total = len(file_names)
    binaries = []
    for file_name in file_names:
        if file_name.endswith(".json"):
            continue
        if file_name in existing:
            counter += 1
            print(f"[{counter}/{total}] Skipping {file_name}: firmware/{version}/{file_name} exists already")
        else:
            binaries.append(file_name)
    manifests = [name for name in file_names if name.endswith(".json")]
    # The manifests go after all binaries, so a device never finds a manifest that refers to a binary that isn't uploaded yet
    for group in (binaries, manifests):
        with ThreadPoolExecutor(max_workers=UPLOAD_THREADS) as executor:
            futures = {executor.submit(upload_file, s3, path, version, name): name for name in group}
            for future in as_completed(futures):
                file_name = futures[future]
                try:
                    future.result()
                except Exception as e:
                    executor.shutdown(cancel_futures=True)
                    exit_with_error(f"Failed to upload {file_name}: {str(e)}")
                counter += 1
                print(f"[{counter}/{total}] Uploaded {file_name} to firmware/{version}/{file_name}")
    if cleanup and not index_only:
        clean_up(s3, path, version, keep_builds)

def get_option_value(name: str, default: str) -> str:
    if name in sys.argv:
        index = sys.argv.index(name)
        if index + 1 < len(sys.argv):
            return sys.argv[index + 1]
        exit_with_error(f"{name} needs a value")
    return default

if __name__ == "__main__":
    print("Tactility CDN Firmware Uploader")
    if "--help" in sys.argv:
        print_help()
        sys.exit()
    # Argument validation
    if len(sys.argv) < 6:
        print_help()
        sys.exit(1)
    main(
        path=sys.argv[1],
        version=sys.argv[2],
        cloudflare_account_id=sys.argv[3],
        cloudflare_token_name=sys.argv[4],
        cloudflare_token_value=sys.argv[5],
        index_only="--index-only" in sys.argv,
        keep_builds=max(int(get_option_value("--keep-builds", str(DEFAULT_KEEP_BUILDS))), 1),
        cleanup="--no-cleanup" not in sys.argv
    )
