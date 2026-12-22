import json
import os
import re
import sys
import boto3

# A new build of the same version replaces its files, so the CDN must not serve cached ones.
# An app build would otherwise get the SDK of an earlier build.
UPLOAD_ARGUMENTS = {"CacheControl": "no-cache"}

SHELL_COLOR_RED = "\033[91m"
SHELL_COLOR_ORANGE = "\033[93m"
SHELL_COLOR_RESET = "\033[m"

def print_warning(message):
    print(f"{SHELL_COLOR_ORANGE}WARNING: {message}{SHELL_COLOR_RESET}")

def print_error(message):
    print(f"{SHELL_COLOR_RED}ERROR: {message}{SHELL_COLOR_RESET}")

def print_help():
    print("Usage: python upload-sdk-files.py [path] [version] [cloudflareAccountId] [cloudflareTokenName] [cloudflareTokenValue]")
    print("       python upload-sdk-files.py --tt [path] [cloudflareAccountId] [cloudflareTokenName] [cloudflareTokenValue]")
    print("")
    print("Options:")
    print("  --index-only                   Upload only index.json")
    print("  --tt                           Upload the tt files that Buildscripts/release-tt.py created in [path]")

def exit_with_error(message):
    print_error(message)
    sys.exit(1)

def create_s3_client(cloudflare_account_id, cloudflare_token_name: str, cloudflare_token_value: str):
    return boto3.client(
        service_name="s3",
        endpoint_url=f"https://{cloudflare_account_id}.r2.cloudflarestorage.com",
        aws_access_key_id=cloudflare_token_name,
        aws_secret_access_key=cloudflare_token_value,
        region_name="auto"
    )

def upload_launcher(path: str, cloudflare_account_id, cloudflare_token_name: str, cloudflare_token_value: str):
    """tt is independent of the SDK version, so it is stored next to the SDK version folders"""
    s3 = create_s3_client(cloudflare_account_id, cloudflare_token_name, cloudflare_token_value)
    # tt.json goes last, so it never announces a version that isn't uploaded yet
    for file_name in ("tt.zip", "tt.json"):
        file_path = os.path.join(path, file_name)
        if not os.path.isfile(file_path):
            exit_with_error(f"File not found: {file_path}")
        print(f"Uploading {file_name} to sdk/{file_name}")
        try:
            s3.upload_file(file_path, "tactility", f"sdk/{file_name}", ExtraArgs=UPLOAD_ARGUMENTS)
        except Exception as e:
            exit_with_error(f"Failed to upload {file_name}: {str(e)}")

def main(path: str, version: str, cloudflare_account_id, cloudflare_token_name: str, cloudflare_token_value: str, index_only: bool):
    if not os.path.exists(path):
        exit_with_error(f"Path not found: {path}")
    s3 = create_s3_client(cloudflare_account_id, cloudflare_token_name, cloudflare_token_value)
    # index.json goes last, so it never refers to files that aren't uploaded yet
    files_to_upload = sorted(os.listdir(path), key=lambda file_name: file_name == 'index.json')
    counter = 1
    total = len(files_to_upload)
    for file_name in files_to_upload:
        if not index_only or file_name == 'index.json':
            object_path = f"sdk/{version}/{file_name}"
            print(f"[{counter}/{total}] Uploading {file_name} to {object_path}")
            file_path = os.path.join(path, file_name)
            try:
                s3.upload_file(file_path, "tactility", object_path, ExtraArgs=UPLOAD_ARGUMENTS)
            except Exception as e:
                exit_with_error(f"Failed to upload {file_name}: {str(e)}")
            counter += 1
    upload_newest_beta(s3, version)

def read_newest_beta_number(s3, object_path):
    """@return the beta number that object_path names, or 0 when it doesn't exist"""
    try:
        body = s3.get_object(Bucket="tactility", Key=object_path)["Body"].read()
    except s3.exceptions.NoSuchKey:
        return 0
    except Exception as e:
        exit_with_error(f"Failed to read {object_path}: {str(e)}")
    try:
        match = re.match(r"^[0-9]+\.[0-9]+\.[0-9]+-beta\.([0-9]+)$", json.loads(body)["version"])
    except (ValueError, KeyError, TypeError):
        match = None
    if match is None:
        exit_with_error(f"Invalid {object_path}: {body!r}")
    return int(match.group(1))

def upload_newest_beta(s3, version):
    """tt builds the beta branch of an app project against the newest beta SDK of its version, which sdk/<version>-beta.json names"""
    match = re.match(r"^([0-9]+\.[0-9]+\.[0-9]+)-beta\.([0-9]+)$", version)
    if match is None:
        return
    object_path = f"sdk/{match.group(1)}-beta.json"
    # A retry of an older upload doesn't move it back. CI publishes the builds of beta one at a time.
    newest = read_newest_beta_number(s3, object_path)
    if newest > int(match.group(2)):
        print(f"Keeping {object_path}: it names beta {newest}")
        return
    print(f"Uploading {object_path}")
    try:
        # Last, so it never names an SDK that isn't uploaded yet
        s3.put_object(Bucket="tactility", Key=object_path, Body=json.dumps({"version": version}).encode("utf-8"), ContentType="application/json")
    except Exception as e:
        exit_with_error(f"Failed to upload {object_path}: {str(e)}")

if __name__ == "__main__":
    print("Tactility CDN SDK Uploader")
    if "--help" in sys.argv:
        print_help()
        sys.exit()
    if "--tt" in sys.argv:
        arguments = [argument for argument in sys.argv[1:] if argument != "--tt"]
        if len(arguments) < 4:
            print_help()
            sys.exit(1)
        upload_launcher(arguments[0], arguments[1], arguments[2], arguments[3])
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
        index_only="--index-only" in sys.argv
    )
