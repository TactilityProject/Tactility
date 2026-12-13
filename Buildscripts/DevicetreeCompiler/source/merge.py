import os

from lark import Lark

from source.files import read_file
from source.models import *
from source.transformer import DtsTransformer
from .exception import DevicetreeException

def _find_include(path: str, including_file: str, include_dirs: list[str]) -> str:
    for directory in [os.path.dirname(including_file), *include_dirs]:
        candidate = os.path.join(directory, path)
        if os.path.isfile(candidate):
            return os.path.realpath(candidate)
    raise DevicetreeException(f"Include '{path}' not found (included from {including_file})")

def _load(file_path: str, parser: Lark, include_dirs: list[str], stack: list[str], verbose: bool) -> list:
    if file_path in stack:
        raise DevicetreeException(f"Include cycle: {' -> '.join(stack + [file_path])}")
    parsed = parser.parse(read_file(file_path))
    if verbose:
        print(parsed.pretty())
    result = []
    for item in DtsTransformer().transform(parsed):
        if type(item) is IncludeDts:
            include_path = _find_include(item.path, file_path, include_dirs)
            result += _load(include_path, parser, include_dirs, stack + [file_path], verbose)
        elif type(item) is DtsVersion and stack:
            continue
        else:
            result.append(item)
    return result

def _is_same_node(left: Device, right: Device) -> bool:
    return left.node_name == right.node_name and left.node_address == right.node_address

def _merge_device(target: Device, source: Device):
    if source.node_alias is not None:
        target.node_alias = source.node_alias
    if source.status is not None:
        target.status = source.status
    for property in source.properties:
        index = next((i for i, existing in enumerate(target.properties) if existing.name == property.name), None)
        if index is None:
            target.properties.append(property)
        else:
            target.properties[index] = property
    for child in source.devices:
        existing = next((device for device in target.devices if _is_same_node(device, child)), None)
        if existing is None:
            target.devices.append(child)
        else:
            _merge_device(existing, child)

def _find_nodes(devices: list[Device], matches) -> list[Device]:
    result = []
    for device in devices:
        if matches(device):
            result.append(device)
        result += _find_nodes(device.devices, matches)
    return result

def _find_node(devices: list[Device], label: str):
    """Finds the node with the label, or else the only node with that node name."""
    labeled = _find_nodes(devices, lambda device: device.node_alias == label)
    if labeled:
        return labeled[0]
    named = _find_nodes(devices, lambda device: device.node_name == label)
    if len(named) > 1:
        raise DevicetreeException(f"Reference '&{label}' is ambiguous: {len(named)} nodes have that name")
    return named[0] if named else None

def _merge_items(items: list) -> list:
    """Merges nodes with the same path and applies &label references in file order."""
    result = []
    statements = set()
    roots = []
    for item in items:
        if type(item) is IncludeC or type(item) is DefineC:
            if item.statement not in statements:
                statements.add(item.statement)
                result.append(item)
        elif type(item) is Device:
            existing = next((root for root in roots if _is_same_node(root, item)), None)
            if existing is None:
                roots.append(item)
                result.append(item)
            else:
                _merge_device(existing, item)
        elif type(item) is NodeReference:
            target = _find_node(roots, item.label)
            if target is None:
                raise DevicetreeException(f"Reference '&{item.label}' not found in devicetree")
            _merge_device(target, item.device)
        else:
            result.append(item)
    return result

def load_devicetree(dts_path: str, parser: Lark, include_dirs: list[str], verbose: bool) -> list:
    items = _load(os.path.realpath(dts_path), parser, include_dirs, [], verbose)
    return _merge_items(items)
