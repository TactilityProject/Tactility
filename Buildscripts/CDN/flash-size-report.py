import html
import json
import os
import sys
import urllib.error
import urllib.request

CDN_BASE_URL = "https://cdn.tactilityproject.org/firmware"
DEVICES_FOLDER = "Devices"
WARN_PERCENTAGE = 90.0

def print_help():
    print("Usage: python flash-size-report.py [version] [outFile]")
    print("     version  CDN folder: develop (default), snapshot or stable")
    print("     outFile  HTML report path (default: flash-size-report.html)")
    print("Run from the repository root.")

def fetch_json(url: str):
    request = urllib.request.Request(url, headers={"User-Agent": "Tactility-Reporting"})
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)

def read_properties_file(path: str) -> dict:
    properties = {}
    with open(path, "r") as file:
        for line in file:
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            key, sep, value = stripped.partition("=")
            if sep:
                properties[key.strip()] = value.strip()
    return properties

def uses_data_partition(properties: dict) -> bool:
    path = properties.get("storage.path")
    if path is None:
        return properties.get("storage.userDataLocation") == "Internal"
    return path == "/data"

def parse_size(text: str) -> int:
    text = text.strip().lower()
    if text.endswith("k"):
        return int(text[:-1], 0) * 1024
    if text.endswith("m"):
        return int(text[:-1], 0) * 1024 * 1024
    return int(text, 0)

def read_app_partition_size(csv_path: str) -> int:
    """The size of the partition that holds the app image: ota_0 or factory"""
    sizes = {}
    with open(csv_path, "r") as file:
        for line in file:
            if line.startswith("#") or not line.strip():
                continue
            columns = [column.strip() for column in line.split(",")]
            if len(columns) >= 5 and columns[1] == "app":
                sizes[columns[0]] = parse_size(columns[4])
    for name in ("ota_0", "factory"):
        if name in sizes:
            return sizes[name]
    raise ValueError(f"No app partition in {csv_path}")

def get_partition_csv(properties: dict) -> str:
    flash_size = properties["hardware.flashSize"].removesuffix("MB")
    variant = "no-sd" if uses_data_partition(properties) else "with-sd"
    return f"partitions-{flash_size}mb-{variant}.csv"

def format_bytes(value: int) -> str:
    return f"{value:,}"

def build_rows(version: str) -> tuple:
    index = fetch_json(f"{CDN_BASE_URL}/{version}/index.json")
    device_ids = sorted({entry["id"] for entry in index["devices"]})
    rows = []
    for device_id in device_ids:
        row = {"id": device_id}
        try:
            properties = read_properties_file(os.path.join(DEVICES_FOLDER, device_id, "device.properties"))
            csv_path = get_partition_csv(properties)
            row["partition_file"] = csv_path
            row["available"] = read_app_partition_size(csv_path)
            row["flash"] = properties["hardware.flashSize"]
            row["target"] = properties.get("hardware.target", "")
            ota = fetch_json(f"{CDN_BASE_URL}/{version}/{device_id}-ota.json")
            row["total"] = int(ota["size"])
            row["percentage"] = row["total"] / row["available"] * 100
        except (OSError, KeyError, ValueError, urllib.error.URLError) as e:
            row["error"] = str(e)
        rows.append(row)
    rows.sort(key=lambda r: -r.get("percentage", -1))
    return rows, index

def render(rows: list, index: dict, version: str) -> str:
    body = []
    for row in rows:
        device = html.escape(row["id"])
        if "error" in row:
            body.append(f'<tr><td>{device}</td><td colspan="7" class="err">{html.escape(row["error"])}</td></tr>')
            continue
        percentage = row["percentage"]
        css = "over" if percentage > 100 else "warn" if percentage >= WARN_PERCENTAGE else "ok"
        body.append(
            f'<tr><td>{device}</td><td>{html.escape(row["target"])}</td><td>{html.escape(row["flash"])}</td>'
            f'<td>{html.escape(row["partition_file"])}</td>'
            f'<td class="n">{format_bytes(row["total"])}</td><td class="n">{format_bytes(row["available"])}</td>'
            f'<td class="n {css}">{format_bytes(row["available"] - row["total"])}</td>'
            f'<td class="n {css}"><div class="bar"><div style="width:{min(percentage, 100):.1f}%"></div></div>{percentage:.1f}%</td></tr>'
        )
    return f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>Tactility flash size report</title>
<style>
body{{font-family:sans-serif;margin:2em}}
table{{border-collapse:collapse}}
th,td{{padding:4px 10px;border-bottom:1px solid #ddd;text-align:left}}
.n{{text-align:right;font-variant-numeric:tabular-nums}}
.bar{{height:6px;background:#eee;margin-bottom:2px}}
.bar div{{height:6px;background:#4a4}}
.warn .bar div{{background:#e90}}
.over .bar div{{background:#c33}}
.warn{{color:#a60}}.over{{color:#c33;font-weight:bold}}.err{{color:#c33}}
</style></head><body>
<h1>Tactility flash size report</h1>
<p>CDN: <code>{html.escape(version)}</code> &middot; version {html.escape(str(index.get("version")))} &middot; commit {html.escape(str(index.get("gitCommit"))[:12])} &middot; built {html.escape(str(index.get("created")))}</p>
<p>Used = size of the deployed app image. Partition size = size of the app partition (<code>ota_0</code> or <code>factory</code>). Available = partition size minus used.</p>
<table><tr><th>Device</th><th>Chip</th><th>Flash</th><th>Partition table</th><th>Used bytes</th><th>Partition size</th><th>Available bytes</th><th>Used</th></tr>
{chr(10).join(body)}
</table></body></html>
"""

def main(version: str, out_file: str):
    if not os.path.isdir(DEVICES_FOLDER):
        print(f"{DEVICES_FOLDER}/ not found: run from the repository root")
        sys.exit(1)
    rows, index = build_rows(version)
    with open(out_file, "w") as file:
        file.write(render(rows, index, version))
    for row in rows:
        if "error" in row:
            print(f"{row['id']:40} ERROR {row['error']}")
        else:
            print(f"{row['id']:40} {row['total']:>10,} / {row['available']:>10,}  {row['percentage']:5.1f}%")
    print(f"Wrote {out_file}")

if __name__ == "__main__":
    if "--help" in sys.argv:
        print_help()
        sys.exit()
    main(
        version=sys.argv[1] if len(sys.argv) > 1 else "develop",
        out_file=sys.argv[2] if len(sys.argv) > 2 else "flash-size-report.html"
    )
