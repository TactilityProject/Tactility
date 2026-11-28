"""
Uploads the files that the firmware downloads instead of embedding to firmware-data/<version>/ on the CDN, with the version
of version.txt:
- the files of Data/system_resources and of the device overlays Devices/<id>/system_resources (see
  Buildscripts/generate-assets.py --remote): <folder>/<stem><extension> is uploaded to <folder>/<stem>-<crc32><extension>
- the language packs that Buildscripts/language-pack.py makes, to language-packs/: <locale>-<id>.tar and <locale>-<id>.json

The name of every file contains the CRC32 of its content or of what it's made from, so a name never gets other content: files
that are on the CDN already are skipped. The .json of a pack is uploaded after its archive and decides whether the pack is
skipped, so the archive and its .json always belong together.

Usage: python upload-remote-assets.py [cloudflareAccountId] [cloudflareTokenName] [cloudflareTokenValue]

Options:
  --dry-run    Only print what would be uploaded

Making the language packs requires the fonttools package: pip install fonttools
"""
import glob
import os
import subprocess
import sys
import tempfile
import zlib

BUCKET = "tactility"
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def remote_name(path: str, data: bytes) -> str:
    """Must match remote_name() of Buildscripts/generate-assets.py"""
    stem, extension = os.path.splitext(os.path.basename(path))
    return f"{stem}-{zlib.crc32(data) & 0xFFFFFFFF:08x}{extension}"


def get_version() -> str:
    with open(os.path.join(ROOT, "version.txt"), "r", encoding="utf-8") as file:
        return file.read().strip()


def find_remote_assets(version: str) -> dict:
    """@return the object path on the CDN for each local file"""
    resource_roots = [os.path.join(ROOT, "Data", "system_resources")] + sorted(glob.glob(os.path.join(ROOT, "Devices", "*", "system_resources")))
    objects = {}
    for resource_root in resource_roots:
        for directory, _, file_names in os.walk(resource_root):
            for file_name in sorted(file_names):
                path = os.path.join(directory, file_name)
                with open(path, "rb") as file:
                    data = file.read()
                folder = os.path.relpath(directory, resource_root).replace(os.sep, "/")
                prefix = f"firmware-data/{version}/" if folder == "." else f"firmware-data/{version}/{folder}/"
                objects[prefix + remote_name(path, data)] = path
    return objects


def find_language_packs(version: str, folder: str) -> dict:
    """Makes the language packs in the folder. @return the object path on the CDN for each, with each .json after its archive"""
    subprocess.run([sys.executable, os.path.join(ROOT, "Buildscripts", "language-pack.py"), folder], check=True)
    objects = {}
    for file_name in sorted(os.listdir(folder), key=lambda name: (os.path.splitext(name)[0], name.endswith(".json"))):
        objects[f"firmware-data/{version}/language-packs/{file_name}"] = os.path.join(folder, file_name)
    return objects


def exists(s3, key: str) -> bool:
    try:
        s3.head_object(Bucket=BUCKET, Key=key)
        return True
    except s3.exceptions.ClientError as error:
        if error.response.get("Error", {}).get("Code") in ("404", "NoSuchKey", "NotFound"):
            return False
        raise


def main():
    dry_run = "--dry-run" in sys.argv
    arguments = [argument for argument in sys.argv[1:] if not argument.startswith("--")]
    if not dry_run and len(arguments) < 3:
        print(__doc__)
        sys.exit(1)
    version = get_version()
    with tempfile.TemporaryDirectory() as packs_folder:
        objects = find_remote_assets(version)
        objects.update(find_language_packs(version, packs_folder))
        if dry_run:
            for key, path in objects.items():
                print(f"{os.path.basename(path)} -> {key}")
            return

        import boto3
        s3 = boto3.client(
            service_name="s3",
            endpoint_url=f"https://{arguments[0]}.r2.cloudflarestorage.com",
            aws_access_key_id=arguments[1],
            aws_secret_access_key=arguments[2],
            region_name="auto"
        )
        for index, (key, path) in enumerate(objects.items(), start=1):
            # A pack is complete when its .json is on the CDN
            check_key = key[:-len(".tar")] + ".json" if key.endswith(".tar") else key
            if exists(s3, check_key):
                print(f"[{index}/{len(objects)}] {key} exists, skipping")
                continue
            print(f"[{index}/{len(objects)}] Uploading {os.path.basename(path)} to {key}")
            # The content of a name never changes
            s3.upload_file(path, BUCKET, key, ExtraArgs={"CacheControl": "public, max-age=31536000, immutable"})


if __name__ == "__main__":
    main()
