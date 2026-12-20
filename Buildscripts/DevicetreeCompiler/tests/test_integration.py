import os
import subprocess
import shutil
import sys
import tempfile

# Path to the compile.py script
# We assume this script is in Buildscripts/DevicetreeCompiler/tests/
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
COMPILE_SCRIPT = os.path.join(PROJECT_ROOT, "compile.py")
TEST_DATA_DIR = os.path.join(SCRIPT_DIR, "data")

def run_compiler(config_path, output_path, extra_arguments=()):
    result = subprocess.run(
        [sys.executable, COMPILE_SCRIPT, config_path, output_path, *extra_arguments],
        capture_output=True,
        text=True,
        cwd=PROJECT_ROOT,
        timeout=60
    )
    return result

def test_compile_success():
    print("Running test_compile_success...")
    with tempfile.TemporaryDirectory() as output_dir:
        result = run_compiler(TEST_DATA_DIR, output_dir)
        
        if result.returncode != 0:
            print(f"FAILED: Compilation failed: {result.stderr} {result.stdout}")
            return False
            
        for filename in ["devicetree.c", "devicetree.h"]:
            generated_path = os.path.join(output_dir, filename)
            expected_path = os.path.join(TEST_DATA_DIR, f"expected_{filename}")
            
            if not os.path.exists(generated_path):
                print(f"FAILED: {filename} not generated")
                return False
                
            if not os.path.exists(expected_path):
                print(f"FAILED: {os.path.basename(expected_path)} not found in test data")
                return False

            diff_result = subprocess.run(["diff", "-u", expected_path, generated_path], capture_output=True, text=True)
            if diff_result.returncode != 0:
                print(f"FAILED: {filename} does not match expected_{filename}")
                print(diff_result.stdout)
                return False
            
        print("PASSED")
        return True

def test_compile_invalid_dts():
    print("Running test_compile_invalid_dts...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        bad_data_dir = os.path.join(tmp_dir, "bad_data")
        os.makedirs(bad_data_dir)
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)
        
        with open(os.path.join(bad_data_dir, "module.yaml"), "w") as f:
            f.write("dts: bad.dts\nbindings: bindings")
        
        with open(os.path.join(bad_data_dir, "bad.dts"), "w") as f:
            f.write("/dts-v1/;\n / { invalid syntax }")
            
        os.makedirs(os.path.join(bad_data_dir, "bindings"))
        
        result = run_compiler(bad_data_dir, output_dir)
        
        if result.returncode == 0:
            print("FAILED: Compilation should have failed but succeeded")
            return False
            
        print("PASSED")
        return True

def write_minmax_config(tmp_dir, device_property_line, binding_min=0, binding_max=3, binding_default=1):
    config_dir = os.path.join(tmp_dir, "minmax_data")
    bindings_dir = os.path.join(config_dir, "bindings")
    os.makedirs(bindings_dir)

    with open(os.path.join(config_dir, "module.yaml"), "w") as f:
        f.write("dts: test.dts\nbindings: bindings")

    with open(os.path.join(config_dir, "test.dts"), "w") as f:
        f.write(f"""/dts-v1/;

/ {{
    compatible = "test,root";
    model = "Test Model";

    test-device@0 {{
        compatible = "test,minmax-device";
        {device_property_line}
    }};
}};
""")

    with open(os.path.join(bindings_dir, "test,root.yaml"), "w") as f:
        f.write("description: Test root binding\ncompatible: \"test,root\"\nproperties:\n  model:\n    type: string\n")

    with open(os.path.join(bindings_dir, "test,minmax-device.yaml"), "w") as f:
        f.write(f"""description: Test min/max binding
compatible: "test,minmax-device"
properties:
  ranged-prop:
    type: int
    default: {binding_default}
    min: {binding_min}
    max: {binding_max}
""")

    return config_dir

def test_minmax_within_range_succeeds():
    print("Running test_minmax_within_range_succeeds...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_minmax_config(tmp_dir, "ranged-prop = <2>;")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
            return False

        print("PASSED")
        return True

def test_minmax_below_minimum_fails():
    print("Running test_minmax_below_minimum_fails...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_minmax_config(tmp_dir, "ranged-prop = <-1>;")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode == 0:
            print("FAILED: Compilation should have failed for a below-minimum value")
            return False

        if "below minimum" not in result.stdout:
            print(f"FAILED: Expected 'below minimum' error message, got: {result.stdout}")
            return False

        print("PASSED")
        return True

def test_minmax_above_maximum_fails():
    print("Running test_minmax_above_maximum_fails...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_minmax_config(tmp_dir, "ranged-prop = <7>;")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode == 0:
            print("FAILED: Compilation should have failed for an above-maximum value")
            return False

        if "above maximum" not in result.stdout:
            print(f"FAILED: Expected 'above maximum' error message, got: {result.stdout}")
            return False

        print("PASSED")
        return True

def test_minmax_out_of_range_default_fails():
    print("Running test_minmax_out_of_range_default_fails...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        # Property omitted from the .dts entirely, so the (invalid) binding default is used.
        config_dir = write_minmax_config(tmp_dir, "", binding_default=9)
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode == 0:
            print("FAILED: Compilation should have failed for an out-of-range default value")
            return False

        if "above maximum" not in result.stdout:
            print(f"FAILED: Expected 'above maximum' error message, got: {result.stdout}")
            return False

        print("PASSED")
        return True

def test_minmax_symbolic_value_skips_validation():
    print("Running test_minmax_symbolic_value_skips_validation...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        # A passed-through symbolic constant can't be range-checked at compile time and must
        # not be rejected just because a min/max is declared.
        config_dir = write_minmax_config(tmp_dir, "ranged-prop = <SOME_DEFINE>;")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded for a symbolic value: {result.stderr} {result.stdout}")
            return False

        print("PASSED")
        return True

def test_or_expression_in_cell():
    print("Running test_or_expression_in_cell...")
    cases = [
        ("ranged-prop = <FLAG_A | FLAG_B>;", "(FLAG_A | FLAG_B)"),
        ("ranged-prop = <(FLAG_A | FLAG_B | 0x4)>;", "(FLAG_A | FLAG_B | 0x4)"),
        ("ranged-prop = <1 FLAG_A|FLAG_B 2>;", "{ 1,(FLAG_A | FLAG_B),2 }"),
    ]
    for device_property_line, expected in cases:
        with tempfile.TemporaryDirectory() as tmp_dir:
            config_dir = write_minmax_config(tmp_dir, device_property_line)
            output_dir = os.path.join(tmp_dir, "output")
            os.makedirs(output_dir)

            result = run_compiler(config_dir, output_dir)

            if result.returncode != 0:
                print(f"FAILED: Compilation failed for '{device_property_line}': {result.stderr} {result.stdout}")
                return False

            with open(os.path.join(output_dir, "devicetree.c")) as f:
                generated = f.read()
            if expected not in generated:
                print(f"FAILED: Expected '{expected}' in devicetree.c for '{device_property_line}'")
                return False

    print("PASSED")
    return True

def test_or_expression_with_phandle_fails():
    print("Running test_or_expression_with_phandle_fails...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_minmax_config(tmp_dir, "ranged-prop = <FLAG_A | &other>;")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode == 0:
            print("FAILED: Compilation should have failed for a phandle in a '|' expression")
            return False

        print("PASSED")
        return True

def write_array_config(tmp_dir, device_property_line):
    config_dir = os.path.join(tmp_dir, "array_data")
    bindings_dir = os.path.join(config_dir, "bindings")
    os.makedirs(bindings_dir)

    with open(os.path.join(config_dir, "module.yaml"), "w") as f:
        f.write("dts: test.dts\nbindings: bindings")

    with open(os.path.join(config_dir, "test.dts"), "w") as f:
        f.write(f"""/dts-v1/;

/ {{
    compatible = "test,root";
    model = "Test Model";

    test-device@0 {{
        compatible = "test,array-device";
        {device_property_line}
    }};
}};
""")

    with open(os.path.join(bindings_dir, "test,root.yaml"), "w") as f:
        f.write("description: Test root binding\ncompatible: \"test,root\"\nproperties:\n  model:\n    type: string\n")

    with open(os.path.join(bindings_dir, "test,array-device.yaml"), "w") as f:
        f.write("""description: Test array binding
compatible: "test,array-device"
properties:
  init-sequence:
    type: array
    element-type: uint8_t
""")

    return config_dir

def test_array_property_generates_static_array_and_length():
    print("Running test_array_property_generates_static_array_and_length...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_array_config(tmp_dir, "init-sequence = [0xFF 0x01 0x00 0x00 0x10 5 0];")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
            return False

        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()

        if "static uint8_t test_device_init_sequence[] = { 0xFF, 0x01, 0x00, 0x00, 0x10, 5, 0 };" not in generated:
            print(f"FAILED: Expected static array declaration not found:\n{generated}")
            return False

        if "(uint8_t*)test_device_init_sequence" not in generated or "\t7\n" not in generated:
            print(f"FAILED: Expected (pointer, length) config params not found:\n{generated}")
            return False

        print("PASSED")
        return True

def test_array_property_defaults_to_null_when_absent():
    print("Running test_array_property_defaults_to_null_when_absent...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_array_config(tmp_dir, "")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
            return False

        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()

        if "NULL,\n\t0" not in generated:
            print(f"FAILED: Expected NULL/0 defaults not found:\n{generated}")
            return False

        print("PASSED")
        return True

def write_reg_config(tmp_dir, node):
    config_dir = os.path.join(tmp_dir, "reg_data")
    bindings_dir = os.path.join(config_dir, "bindings")
    os.makedirs(bindings_dir)

    with open(os.path.join(config_dir, "module.yaml"), "w") as f:
        f.write("dts: test.dts\nbindings: bindings")

    with open(os.path.join(config_dir, "test.dts"), "w") as f:
        f.write(f"""/dts-v1/;

/ {{
    compatible = "test,root";
    model = "Test Model";

    {node} {{
        compatible = "test,reg-device";
        reg = <0x5D>;
    }};
}};
""")

    with open(os.path.join(bindings_dir, "test,root.yaml"), "w") as f:
        f.write("description: Test root binding\ncompatible: \"test,root\"\nproperties:\n  model:\n    type: string\n")

    with open(os.path.join(bindings_dir, "test,reg-device.yaml"), "w") as f:
        f.write("description: Test reg binding\ncompatible: \"test,reg-device\"\nproperties:\n  reg:\n    type: int\n")

    return config_dir

def test_reg_is_address_without_unit_address():
    print("Running test_reg_is_address_without_unit_address...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_reg_config(tmp_dir, "touch")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
            return False

        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()

        if ".address = 0x5D," not in generated:
            print(f"FAILED: Expected the reg value as address:\n{generated}")
            return False

        print("PASSED")
        return True

def test_unit_address_mismatch_warns():
    print("Running test_unit_address_mismatch_warns...")
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_reg_config(tmp_dir, "touch@10")
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)

        result = run_compiler(config_dir, output_dir)

        if result.returncode != 0:
            print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
            return False

        if "different reg value" not in result.stdout:
            print(f"FAILED: Expected a warning, got: {result.stdout}")
            return False

        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()

        if ".address = 16," not in generated:
            print(f"FAILED: Expected the unit address as address:\n{generated}")
            return False

        print("PASSED")
        return True

def test_compile_missing_config():
    print("Running test_compile_missing_config...")
    with tempfile.TemporaryDirectory() as output_dir:
        result = run_compiler("/non/existent/path", output_dir)
        
        if result.returncode == 0:
            print("FAILED: Compilation should have failed for non-existent path")
            return False
        
        if "Directory not found" not in result.stdout:
            print(f"FAILED: Expected 'Directory not found' error message, got: {result.stdout}")
            return False
            
        print("PASSED")
        return True

def write_partition_table_config(tmp_dir, fatfs_node, partition_lines):
    config_dir = os.path.join(tmp_dir, "partition_data")
    bindings_dir = os.path.join(config_dir, "bindings")
    os.makedirs(bindings_dir)

    with open(os.path.join(config_dir, "module.yaml"), "w") as f:
        f.write("dts: test.dts\nbindings: bindings")

    with open(os.path.join(config_dir, "test.dts"), "w") as f:
        f.write(f"""/dts-v1/;

/ {{
    compatible = "test,root";
    model = "Test Model";

    {fatfs_node}
}};
""")

    with open(os.path.join(bindings_dir, "test,root.yaml"), "w") as f:
        f.write("description: Test root binding\ncompatible: \"test,root\"\nproperties:\n  model:\n    type: string\n")

    with open(os.path.join(bindings_dir, "espressif,esp32-flash-fatfs.yaml"), "w") as f:
        f.write("description: Test flash FAT binding\ncompatible: \"espressif,esp32-flash-fatfs\"\nproperties:\n"
                "  partition-label:\n    type: string\n  mount-path:\n    type: string\n")

    csv_path = os.path.join(tmp_dir, "partitions.csv")
    with open(csv_path, "w") as f:
        f.write("# Name, Type, SubType, Offset, Size, Flags\nnvs, data, nvs, , 0x6000,\nfactory, app, factory, , 0x100000,\n")
        f.write(partition_lines)

    return config_dir, csv_path

FATFS_NODE = """flash_fatfs0 {
        compatible = "espressif,esp32-flash-fatfs";
        partition-label = "data";
        mount-path = "/data";
    };"""

DISABLED_FATFS_NODE = """flash_fatfs0 {
        compatible = "espressif,esp32-flash-fatfs";
        status = "disabled";
        partition-label = "data";
        mount-path = "/data";
    };"""

def run_partition_table_case(fatfs_node, partition_lines):
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir, csv_path = write_partition_table_config(tmp_dir, fatfs_node, partition_lines)
        output_dir = os.path.join(tmp_dir, "output")
        os.makedirs(output_dir)
        return run_compiler(config_dir, output_dir, [f"--partition-table={csv_path}"])

def test_partition_table_matching_succeeds():
    print("Running test_partition_table_matching_succeeds...")
    result = run_partition_table_case(FATFS_NODE, "data, data, fat, , 1000k,\n")
    if result.returncode != 0:
        print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def test_partition_table_numeric_type_succeeds():
    print("Running test_partition_table_numeric_type_succeeds...")
    result = run_partition_table_case(FATFS_NODE, "data, 0x01, 0x81, , 1000k,\n")
    if result.returncode != 0:
        print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def test_partition_table_missing_partition_fails():
    print("Running test_partition_table_missing_partition_fails...")
    result = run_partition_table_case(FATFS_NODE, "")
    if result.returncode == 0 or "is not a FAT partition" not in result.stdout:
        print(f"FAILED: Expected a missing partition error, got: {result.stdout}")
        return False
    print("PASSED")
    return True

def test_partition_table_unused_partition_fails():
    print("Running test_partition_table_unused_partition_fails...")
    result = run_partition_table_case("", "data, data, fat, , 1000k,\n")
    if result.returncode == 0 or "has no espressif,esp32-flash-fatfs node" not in result.stdout:
        print(f"FAILED: Expected an unused partition error, got: {result.stdout}")
        return False
    print("PASSED")
    return True

def test_partition_table_ignores_disabled_node():
    print("Running test_partition_table_ignores_disabled_node...")
    result = run_partition_table_case(DISABLED_FATFS_NODE, "")
    if result.returncode != 0:
        print(f"FAILED: Compilation should have succeeded: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def write_include_config(tmp_dir, board_dts, files):
    config_dir = os.path.join(tmp_dir, "include_data")
    bindings_dir = os.path.join(config_dir, "bindings")
    os.makedirs(bindings_dir)

    with open(os.path.join(config_dir, "module.yaml"), "w") as f:
        f.write("dts: test.dts\nbindings: bindings")

    with open(os.path.join(config_dir, "test.dts"), "w") as f:
        f.write(board_dts)

    for name, content in files.items():
        with open(os.path.join(config_dir, name), "w") as f:
            f.write(content)

    with open(os.path.join(bindings_dir, "test,root.yaml"), "w") as f:
        f.write("description: Test root binding\ncompatible: \"test,root\"\nproperties:\n  model:\n    type: string\n")

    with open(os.path.join(bindings_dir, "test,generic-device.yaml"), "w") as f:
        f.write("description: Test binding\ncompatible: \"test,generic-device\"\nproperties:\n  int-prop:\n    type: int\n  string-prop:\n    type: string\n")

    return config_dir

INCLUDE_DTSI = """/dts-v1/;

#include <shared_include.h>

/ {
    shared: shared-device {
        compatible = "test,generic-device";
        status = "disabled";
        int-prop = <1>;
        string-prop = "shared";

        child-a {
            compatible = "test,generic-device";
            int-prop = <2>;
            string-prop = "x";
        };
    };
};
"""

def test_include_and_reference_override():
    print("Running test_include_and_reference_override...")
    board = """/dts-v1/;

/include/ "shared.dtsi"

#include <shared_include.h>

/ {
    compatible = "test,root";
    model = "Test Model";

    board-device {
        compatible = "test,generic-device";
        int-prop = <3>;
        string-prop = "x";
    };
};

&shared {
    status = "okay";
    int-prop = <10>;

    child-b {
        compatible = "test,generic-device";
        int-prop = <4>;
        string-prop = "x";
    };
};
"""
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_include_config(tmp_dir, board, {"shared.dtsi": INCLUDE_DTSI})
        output_dir = os.path.join(tmp_dir, "output")
        result = run_compiler(config_dir, output_dir)
        if result.returncode != 0:
            print(f"FAILED: Compilation failed: {result.stderr} {result.stdout}")
            return False
        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()
        expected = [
            "{ &shared_device, \"test,generic-device\", DTS_DEVICE_STATUS_OKAY }",
            "\t10,\n\t\"shared\"",
            "{ &child_a, \"test,generic-device\", DTS_DEVICE_STATUS_OKAY }",
            "{ &child_b, \"test,generic-device\", DTS_DEVICE_STATUS_OKAY }",
        ]
        for text in expected:
            if text not in generated:
                print(f"FAILED: '{text}' not found in generated code:\n{generated}")
                return False
        if generated.count("#include <shared_include.h>") != 1:
            print("FAILED: Duplicate C include was not removed")
            return False
        if generated.index("&shared_device") > generated.index("&board_device"):
            print("FAILED: Included nodes must come before the nodes of the including file")
            return False
    print("PASSED")
    return True

def run_include_failure_case(board, files):
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_include_config(tmp_dir, board, files)
        return run_compiler(config_dir, os.path.join(tmp_dir, "output"))

def test_reference_to_unknown_label_fails():
    print("Running test_reference_to_unknown_label_fails...")
    board = """/dts-v1/;

/ {
    compatible = "test,root";
    model = "Test Model";
};

&missing {
    int-prop = <1>;
};
"""
    result = run_include_failure_case(board, {})
    if result.returncode == 0 or "'&missing' not found" not in result.stdout:
        print(f"FAILED: Expected an unknown reference error: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def test_reference_prefers_label_over_node_name():
    print("Running test_reference_prefers_label_over_node_name...")
    board = """/dts-v1/;

/ {
    compatible = "test,root";
    model = "Test Model";

    shared {
        compatible = "test,generic-device";
        int-prop = <1>;
        string-prop = "named";
    };

    shared: labeled-device {
        compatible = "test,generic-device";
        int-prop = <2>;
        string-prop = "labeled";
    };
};

&shared {
    int-prop = <10>;
};
"""
    with tempfile.TemporaryDirectory() as tmp_dir:
        config_dir = write_include_config(tmp_dir, board, {})
        output_dir = os.path.join(tmp_dir, "output")
        result = run_compiler(config_dir, output_dir)
        if result.returncode != 0:
            print(f"FAILED: Compilation failed: {result.stderr} {result.stdout}")
            return False
        with open(os.path.join(output_dir, "devicetree.c")) as f:
            generated = f.read()
        if "\t10,\n\t\"labeled\"" not in generated or "\t1,\n\t\"named\"" not in generated:
            print(f"FAILED: Expected the labeled node to be changed:\n{generated}")
            return False
    print("PASSED")
    return True

def test_reference_to_ambiguous_node_name_fails():
    print("Running test_reference_to_ambiguous_node_name_fails...")
    board = """/dts-v1/;

/ {
    compatible = "test,root";
    model = "Test Model";

    parent-a {
        compatible = "test,generic-device";
        int-prop = <1>;
        string-prop = "a";

        shared {
            compatible = "test,generic-device";
            int-prop = <2>;
            string-prop = "x";
        };
    };

    parent-b {
        compatible = "test,generic-device";
        int-prop = <3>;
        string-prop = "b";

        shared {
            compatible = "test,generic-device";
            int-prop = <4>;
            string-prop = "y";
        };
    };
};

&shared {
    int-prop = <10>;
};
"""
    result = run_include_failure_case(board, {})
    if result.returncode == 0 or "'&shared' is ambiguous" not in result.stdout:
        print(f"FAILED: Expected an ambiguous reference error: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def test_include_cycle_fails():
    print("Running test_include_cycle_fails...")
    board = """/dts-v1/;

/include/ "a.dtsi"

/ {
    compatible = "test,root";
    model = "Test Model";
};
"""
    cycle = '/dts-v1/;\n\n/include/ "a.dtsi"\n\n/ {\n};\n'
    result = run_include_failure_case(board, {"a.dtsi": cycle})
    if result.returncode == 0 or "Include cycle" not in result.stdout:
        print(f"FAILED: Expected an include cycle error: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

def test_missing_include_fails():
    print("Running test_missing_include_fails...")
    board = """/dts-v1/;

/include/ "missing.dtsi"

/ {
    compatible = "test,root";
    model = "Test Model";
};
"""
    result = run_include_failure_case(board, {})
    if result.returncode == 0 or "Include 'missing.dtsi' not found" not in result.stdout:
        print(f"FAILED: Expected a missing include error: {result.stderr} {result.stdout}")
        return False
    print("PASSED")
    return True

if __name__ == "__main__":
    tests = [
        test_compile_success,
        test_compile_invalid_dts,
        test_compile_missing_config,
        test_minmax_within_range_succeeds,
        test_minmax_below_minimum_fails,
        test_minmax_above_maximum_fails,
        test_minmax_out_of_range_default_fails,
        test_minmax_symbolic_value_skips_validation,
        test_or_expression_in_cell,
        test_or_expression_with_phandle_fails,
        test_array_property_generates_static_array_and_length,
        test_array_property_defaults_to_null_when_absent,
        test_reg_is_address_without_unit_address,
        test_unit_address_mismatch_warns,
        test_partition_table_matching_succeeds,
        test_partition_table_numeric_type_succeeds,
        test_partition_table_missing_partition_fails,
        test_partition_table_unused_partition_fails,
        test_partition_table_ignores_disabled_node,
        test_include_and_reference_override,
        test_reference_to_unknown_label_fails,
        test_reference_prefers_label_over_node_name,
        test_reference_to_ambiguous_node_name_fails,
        test_include_cycle_fails,
        test_missing_include_fails
    ]
    
    failed = 0
    for test in tests:
        if not test():
            failed += 1
            
    if failed > 0:
        print(f"\n{failed} tests failed")
        sys.exit(1)
    else:
        print("\nAll tests passed")
        sys.exit(0)
