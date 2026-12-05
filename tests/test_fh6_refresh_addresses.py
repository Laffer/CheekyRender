import importlib.util
from pathlib import Path
import struct
import sys
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "fh6_refresh_addresses.py"
SPEC = importlib.util.spec_from_file_location("fh6_refresh_addresses", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
refresh = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = refresh
SPEC.loader.exec_module(refresh)


class FakeReader:
    def __init__(self, segments):
        self.segments = segments

    def read_available(self, address, size):
        for base, data in self.segments:
            if base <= address < base + len(data):
                offset = address - base
                return bytes(data[offset : offset + size])
        return b""

    def read(self, address, size):
        data = self.read_available(address, size)
        if len(data) != size:
            raise refresh.DiscoveryError("synthetic read failed")
        return data

    def read_pointer(self, address):
        return struct.unpack("<Q", self.read(address, 8))[0]


class Fh6RefreshAddressTests(unittest.TestCase):
    def test_masked_signature_scan(self):
        signature = bytes.fromhex("88 3D 11 22 33 44 80 3D 55 66 77 88 00 0F 85")
        data = b"prefix" + signature + b"suffix"
        self.assertEqual(list(refresh.find_masked(data, refresh.STATE_SIGNATURE)), [6])

    def test_masked_signature_rejects_near_match(self):
        signature = bytes.fromhex("88 3D 11 22 33 44 80 3D 55 66 77 88 01 0F 85")
        self.assertEqual(list(refresh.find_masked(signature, refresh.STATE_SIGNATURE)), [])

    def test_padded_follow_transform_validation(self):
        valid = (
            10.0,
            20.0,
            30.0,
            1.0,
            1.0,
            0.0,
            0.0,
            0.0,
            0.0,
            1.0,
            0.0,
            0.0,
            0.0,
            0.0,
            1.0,
            0.0,
        )
        self.assertTrue(refresh.valid_follow_transform(struct.pack("<16f", *valid)))
        invalid = list(valid)
        invalid[8] = 0.5
        self.assertFalse(refresh.valid_follow_transform(struct.pack("<16f", *invalid)))

    def test_state_tracker_requires_alternating_stable_transitions(self):
        tracker = refresh.StateTracker(0x1234)
        values = [1, 1, 1, 0, 0, 0, 1, 1, 1]
        for value in values:
            tracker.observe(value)
        self.assertTrue(tracker.armed)
        self.assertEqual(tracker.cycles, 1)
        self.assertFalse(tracker.eliminated)

    def test_state_tracker_rejects_non_boolean_value(self):
        tracker = refresh.StateTracker(0x1234)
        tracker.observe(2)
        self.assertTrue(tracker.eliminated)

    def test_recovers_original_vtable_from_bridge_clone(self):
        module = refresh.Module(0x140000000, 0x10000, "ForzaHorizon6.exe")
        sections = [
            refresh.PeSection(".rdata", 0x2000, 0x1000, 0),
            refresh.PeSection(".text", 0x5000, 0x1000, refresh.IMAGE_SCN_MEM_EXECUTE),
        ]
        complete_object_locator = module.base + 0x2080
        original = module.base + 0x2208
        clone = 0x200000008
        entries = [module.base + 0x5100 + index * 8 for index in range(64)]

        image = bytearray(0x10000)
        struct.pack_into("<Q", image, original - module.base - 8, complete_object_locator)
        struct.pack_into("<64Q", image, original - module.base, *entries)
        clone_data = bytearray(8 + 64 * 8)
        struct.pack_into("<Q", clone_data, 0, complete_object_locator)
        clone_entries = list(entries)
        clone_entries[12] = 0x7FFF00001234
        struct.pack_into("<64Q", clone_data, 8, *clone_entries)
        reader = FakeReader(
            [(module.base, image), (clone - 8, clone_data)]
        )

        recovered = refresh.recover_original_vtable(
            reader,
            clone,
            module,
            sections,
            ignored_slots=(12,),
            required_executable_slots=(4, 12),
        )
        self.assertEqual(recovered, original)

    def test_rejects_clone_when_untouched_slots_do_not_match(self):
        module = refresh.Module(0x140000000, 0x10000, "ForzaHorizon6.exe")
        sections = [
            refresh.PeSection(".rdata", 0x2000, 0x1000, 0),
            refresh.PeSection(".text", 0x5000, 0x1000, refresh.IMAGE_SCN_MEM_EXECUTE),
        ]
        complete_object_locator = module.base + 0x2080
        original = module.base + 0x2208
        clone = 0x200000008
        entries = [module.base + 0x5100 + index * 8 for index in range(64)]
        image = bytearray(0x10000)
        struct.pack_into("<Q", image, original - module.base - 8, complete_object_locator)
        struct.pack_into("<64Q", image, original - module.base, *entries)
        clone_data = bytearray(8 + 64 * 8)
        struct.pack_into("<Q", clone_data, 0, complete_object_locator)
        clone_entries = list(entries)
        clone_entries[11] = 0x7FFF00001111
        clone_entries[12] = 0x7FFF00001234
        struct.pack_into("<64Q", clone_data, 8, *clone_entries)
        reader = FakeReader(
            [(module.base, image), (clone - 8, clone_data)]
        )

        with self.assertRaises(refresh.DiscoveryError):
            refresh.recover_original_vtable(
                reader,
                clone,
                module,
                sections,
                ignored_slots=(12,),
                required_executable_slots=(4, 12),
            )

    def test_extracts_layout_fields_and_formats_profile(self):
        source = Path(__file__).resolve().parents[1] / "src" / "core" / "fh6_driver_profile.cpp"
        layout = refresh.extract_current_layout_fields(source)
        self.assertIsNotNone(layout)
        self.assertEqual(len(layout), 13)
        self.assertEqual(layout[0], 0x310)
        result = refresh.AddressResult(
            package_version="9.8.7.6",
            process_id=123,
            module_base=0x140000000,
            module_size=0x10000000,
            driver_vtable_rva=0x111111,
            follow_vtable_rva=0x222222,
            follow2_vtable_rva=0x333333,
            race_state_rva=0x444444,
            driver_position_getter_rva=0x555555,
            driver_position_consumer_return_rva=0x666666,
            driver_world_position_offset=0x778,
        )
        formatted = refresh.format_profile_entry(result, layout)
        self.assertIn('L"9.8.7.6"', formatted)
        self.assertIn("0x00111111U", formatted)
        self.assertIn("{0x00222222U, 0x00333333U}", formatted)
        self.assertIn("0x00444444U", formatted)
        self.assertTrue(formatted.endswith("        0x555555U,\n        0x666666U,\n        0x778U,\n    },"))

    def test_registry_scan_is_non_exhaustive_by_default(self):
        parser = refresh.build_argument_parser()
        regular = parser.parse_args([])
        exhaustive = parser.parse_args(["--exhaustive-registry-scan"])
        self.assertFalse(regular.exhaustive_registry_scan)
        self.assertTrue(exhaustive.exhaustive_registry_scan)


if __name__ == "__main__":
    unittest.main()
