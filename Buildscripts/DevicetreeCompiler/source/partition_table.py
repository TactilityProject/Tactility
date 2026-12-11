from source.models import Device
from source.exception import DevicetreeException

FLASH_FATFS_COMPATIBLE = "espressif,esp32-flash-fatfs"

# ESP-IDF accepts a type and subtype by name or by number
DATA_TYPES = ("data", "1", "0x1", "0x01")
FAT_SUBTYPES = ("fat", "129", "0x81")

def read_fat_partition_labels(csv_path: str) -> list[str]:
    labels = []
    with open(csv_path, "r") as file:
        for line in file:
            if line.strip().startswith("#") or not line.strip():
                continue
            columns = [column.strip() for column in line.split(",")]
            if len(columns) >= 3 and columns[1].lower() in DATA_TYPES and columns[2].lower() in FAT_SUBTYPES:
                labels.append(columns[0])
    return labels

def get_property_value(device: Device, name: str):
    for device_property in device.properties:
        if device_property.name == name:
            return device_property.value
    return None

def find_flash_fatfs_labels(devices: list, labels: list[str]):
    for device in devices:
        if device.status != "disabled" and get_property_value(device, "compatible") == FLASH_FATFS_COMPATIBLE:
            labels.append(get_property_value(device, "partition-label"))
        find_flash_fatfs_labels(device.devices, labels)

def validate_partition_table(items: list[object], csv_path: str):
    """Fails when the enabled flash FAT nodes and the FAT partitions of the table don't match"""
    devices = [item for item in items if isinstance(item, Device)]
    node_labels = []
    find_flash_fatfs_labels(devices, node_labels)
    partition_labels = read_fat_partition_labels(csv_path)
    for label in node_labels:
        if label not in partition_labels:
            raise DevicetreeException(f"Partition '{label}' of a {FLASH_FATFS_COMPATIBLE} node is not a FAT partition in {csv_path}")
    for label in partition_labels:
        if label not in node_labels:
            raise DevicetreeException(f"FAT partition '{label}' of {csv_path} has no {FLASH_FATFS_COMPATIBLE} node in the devicetree")
