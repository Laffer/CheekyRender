#!/usr/bin/env python3
"""Discover and validate FH6 camera and stereo profile addresses.

This tool is deliberately read-only with respect to the game. It opens the
FH6 process with PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ and only
uses process/module snapshots, VirtualQueryEx, and ReadProcessMemory.
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
import time
from typing import Iterable, Iterator, Sequence


PROCESS_VM_READ = 0x0010
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
TH32CS_SNAPPROCESS = 0x00000002
TH32CS_SNAPMODULE = 0x00000008
TH32CS_SNAPMODULE32 = 0x00000010
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

MEM_COMMIT = 0x1000
MEM_PRIVATE = 0x20000
PAGE_NOACCESS = 0x01
PAGE_READWRITE = 0x04
PAGE_WRITECOPY = 0x08
PAGE_EXECUTE_READWRITE = 0x40
PAGE_EXECUTE_WRITECOPY = 0x80
PAGE_GUARD = 0x100
WRITABLE_PROTECTIONS = {
    PAGE_READWRITE,
    PAGE_WRITECOPY,
    PAGE_EXECUTE_READWRITE,
    PAGE_EXECUTE_WRITECOPY,
}

ERROR_BAD_LENGTH = 24
ERROR_INSUFFICIENT_BUFFER = 122
APPMODEL_ERROR_NO_PACKAGE = 15700
IMAGE_SCN_MEM_EXECUTE = 0x20000000

REGISTRY_STRIDE = 0x48
REGISTRY_CONTROLLER_OFFSET = 0x38
FOLLOW_TRANSFORM_OFFSET = 0x310
VTABLE_UPDATE_SLOT = 12
VTABLE_EFFECT_UPDATE_SLOT = 6
SCAN_CHUNK_BYTES = 8 * 1024 * 1024
SCAN_OVERLAP_BYTES = 0x100
CLONE_COMPARISON_SLOTS = 64
STATE_SIGNATURE: tuple[int | None, ...] = (
    0x88,
    0x3D,
    None,
    None,
    None,
    None,
    0x80,
    0x3D,
    None,
    None,
    None,
    None,
    0x00,
    0x0F,
    0x85,
)


class DiscoveryError(RuntimeError):
    """A precise, user-actionable discovery failure."""


@dataclass(frozen=True)
class MemoryRegion:
    base: int
    size: int
    state: int
    protect: int
    kind: int


@dataclass(frozen=True)
class Module:
    base: int
    size: int
    path: str


@dataclass(frozen=True)
class PeSection:
    name: str
    rva: int
    size: int
    characteristics: int

    @property
    def executable(self) -> bool:
        return bool(self.characteristics & IMAGE_SCN_MEM_EXECUTE)


@dataclass(frozen=True)
class CameraController:
    name: str
    registry_entry: int
    object_address: int
    vtable_address: int
    update_callback: int
    recovered_from_clone: bool = False


@dataclass(frozen=True)
class AddressResult:
    package_version: str
    process_id: int
    module_base: int
    module_size: int
    driver_vtable_rva: int
    follow_vtable_rva: int
    follow2_vtable_rva: int
    race_state_rva: int
    driver_position_getter_rva: int
    driver_position_consumer_return_rva: int
    driver_world_position_offset: int

    def as_dict(self) -> dict[str, int | str]:
        return {
            "package_version": self.package_version,
            "process_id": self.process_id,
            "module_base": f"0x{self.module_base:016X}",
            "module_size": f"0x{self.module_size:X}",
            "driver_vtable_rva": f"0x{self.driver_vtable_rva:08X}",
            "follow_vtable_rva": f"0x{self.follow_vtable_rva:08X}",
            "follow2_vtable_rva": f"0x{self.follow2_vtable_rva:08X}",
            "race_state_rva": f"0x{self.race_state_rva:08X}",
            "driver_position_getter_rva": f"0x{self.driver_position_getter_rva:08X}",
            "driver_position_consumer_return_rva": f"0x{self.driver_position_consumer_return_rva:08X}",
            "driver_world_position_offset": f"0x{self.driver_world_position_offset:X}",
        }


if os.name == "nt":
    ULONG_PTR = ctypes.c_size_t

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ULONG_PTR),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", wintypes.LONG),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * 260),
        ]


    class MODULEENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("th32ModuleID", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("GlblcntUsage", wintypes.DWORD),
            ("ProccntUsage", wintypes.DWORD),
            ("modBaseAddr", ctypes.c_void_p),
            ("modBaseSize", wintypes.DWORD),
            ("hModule", wintypes.HMODULE),
            ("szModule", wintypes.WCHAR * 256),
            ("szExePath", wintypes.WCHAR * 260),
        ]


    class MEMORY_BASIC_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("BaseAddress", ctypes.c_void_p),
            ("AllocationBase", ctypes.c_void_p),
            ("AllocationProtect", wintypes.DWORD),
            ("PartitionId", wintypes.WORD),
            ("RegionSize", ctypes.c_size_t),
            ("State", wintypes.DWORD),
            ("Protect", wintypes.DWORD),
            ("Type", wintypes.DWORD),
        ]


    class VS_FIXEDFILEINFO(ctypes.Structure):
        _fields_ = [
            ("dwSignature", wintypes.DWORD),
            ("dwStrucVersion", wintypes.DWORD),
            ("dwFileVersionMS", wintypes.DWORD),
            ("dwFileVersionLS", wintypes.DWORD),
            ("dwProductVersionMS", wintypes.DWORD),
            ("dwProductVersionLS", wintypes.DWORD),
            ("dwFileFlagsMask", wintypes.DWORD),
            ("dwFileFlags", wintypes.DWORD),
            ("dwFileOS", wintypes.DWORD),
            ("dwFileType", wintypes.DWORD),
            ("dwFileSubtype", wintypes.DWORD),
            ("dwFileDateMS", wintypes.DWORD),
            ("dwFileDateLS", wintypes.DWORD),
        ]


    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    version_dll = ctypes.WinDLL("version", use_last_error=True)

    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.Process32FirstW.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(PROCESSENTRY32W),
    ]
    kernel32.Process32FirstW.restype = wintypes.BOOL
    kernel32.Process32NextW.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(PROCESSENTRY32W),
    ]
    kernel32.Process32NextW.restype = wintypes.BOOL
    kernel32.Module32FirstW.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(MODULEENTRY32W),
    ]
    kernel32.Module32FirstW.restype = wintypes.BOOL
    kernel32.Module32NextW.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(MODULEENTRY32W),
    ]
    kernel32.Module32NextW.restype = wintypes.BOOL
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL
    kernel32.ReadProcessMemory.argtypes = [
        wintypes.HANDLE,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_size_t),
    ]
    kernel32.ReadProcessMemory.restype = wintypes.BOOL
    kernel32.VirtualQueryEx.argtypes = [
        wintypes.HANDLE,
        ctypes.c_void_p,
        ctypes.POINTER(MEMORY_BASIC_INFORMATION),
        ctypes.c_size_t,
    ]
    kernel32.VirtualQueryEx.restype = ctypes.c_size_t
    kernel32.GetPackageFullName.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(wintypes.UINT),
        wintypes.LPWSTR,
    ]
    kernel32.GetPackageFullName.restype = wintypes.LONG

    version_dll.GetFileVersionInfoSizeW.argtypes = [
        wintypes.LPCWSTR,
        ctypes.POINTER(wintypes.DWORD),
    ]
    version_dll.GetFileVersionInfoSizeW.restype = wintypes.DWORD
    version_dll.GetFileVersionInfoW.argtypes = [
        wintypes.LPCWSTR,
        wintypes.DWORD,
        wintypes.DWORD,
        ctypes.c_void_p,
    ]
    version_dll.GetFileVersionInfoW.restype = wintypes.BOOL
    version_dll.VerQueryValueW.argtypes = [
        ctypes.c_void_p,
        wintypes.LPCWSTR,
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(wintypes.UINT),
    ]
    version_dll.VerQueryValueW.restype = wintypes.BOOL


def windows_error(operation: str) -> DiscoveryError:
    code = ctypes.get_last_error()
    return DiscoveryError(f"{operation} failed: {ctypes.WinError(code)}")


def require_windows_x64() -> None:
    if os.name != "nt":
        raise DiscoveryError("this script only supports Windows")
    if ctypes.sizeof(ctypes.c_void_p) != 8:
        raise DiscoveryError("run the script with 64-bit Python")


def close_handle(handle: int) -> None:
    if handle and handle != INVALID_HANDLE_VALUE:
        kernel32.CloseHandle(handle)


def process_ids_named(process_name: str) -> list[int]:
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot == INVALID_HANDLE_VALUE:
        raise windows_error("CreateToolhelp32Snapshot(processes)")
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        if not kernel32.Process32FirstW(snapshot, ctypes.byref(entry)):
            raise windows_error("Process32FirstW")
        result: list[int] = []
        wanted = process_name.casefold()
        while True:
            if entry.szExeFile.casefold() == wanted:
                result.append(int(entry.th32ProcessID))
            if not kernel32.Process32NextW(snapshot, ctypes.byref(entry)):
                break
        return result
    finally:
        close_handle(snapshot)


def main_module_for_process(process_id: int, process_name: str) -> Module:
    flags = TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32
    snapshot = None
    for _ in range(8):
        ctypes.set_last_error(0)
        candidate = kernel32.CreateToolhelp32Snapshot(flags, process_id)
        if candidate != INVALID_HANDLE_VALUE:
            snapshot = candidate
            break
        if ctypes.get_last_error() != ERROR_BAD_LENGTH:
            break
        time.sleep(0.02)
    if snapshot is None:
        raise windows_error("CreateToolhelp32Snapshot(modules)")
    try:
        entry = MODULEENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        if not kernel32.Module32FirstW(snapshot, ctypes.byref(entry)):
            raise windows_error("Module32FirstW")
        wanted = process_name.casefold()
        first: Module | None = None
        while True:
            module = Module(
                base=int(entry.modBaseAddr or 0),
                size=int(entry.modBaseSize),
                path=str(entry.szExePath),
            )
            if first is None:
                first = module
            if entry.szModule.casefold() == wanted:
                return module
            if not kernel32.Module32NextW(snapshot, ctypes.byref(entry)):
                break
        if first is None:
            raise DiscoveryError(f"PID {process_id} has no visible modules")
        return first
    finally:
        close_handle(snapshot)


class ProcessReader:
    def __init__(self, process_id: int):
        self.process_id = process_id
        self.handle = kernel32.OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
            False,
            process_id,
        )
        if not self.handle:
            raise windows_error(f"OpenProcess({process_id})")

    def close(self) -> None:
        if self.handle:
            close_handle(self.handle)
            self.handle = None

    def __enter__(self) -> "ProcessReader":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def read_available(self, address: int, size: int) -> bytes:
        if size <= 0:
            return b""
        buffer = ctypes.create_string_buffer(size)
        received = ctypes.c_size_t()
        success = kernel32.ReadProcessMemory(
            self.handle,
            ctypes.c_void_p(address),
            buffer,
            size,
            ctypes.byref(received),
        )
        if not success and received.value == 0:
            return b""
        return buffer.raw[: received.value]

    def read(self, address: int, size: int) -> bytes:
        data = self.read_available(address, size)
        if len(data) != size:
            raise DiscoveryError(
                f"could not read {size} bytes at 0x{address:016X} "
                f"(read {len(data)})"
            )
        return data

    def read_pointer(self, address: int) -> int:
        return struct.unpack("<Q", self.read(address, 8))[0]

    def read_byte(self, address: int) -> int:
        return self.read(address, 1)[0]

    def regions(self) -> Iterator[MemoryRegion]:
        address = 0x10000
        maximum = 0x7FFF_FFFF_FFFF
        information = MEMORY_BASIC_INFORMATION()
        while address < maximum:
            received = kernel32.VirtualQueryEx(
                self.handle,
                ctypes.c_void_p(address),
                ctypes.byref(information),
                ctypes.sizeof(information),
            )
            if received != ctypes.sizeof(information):
                break
            base = int(information.BaseAddress or 0)
            size = int(information.RegionSize)
            if size <= 0:
                break
            yield MemoryRegion(
                base=base,
                size=size,
                state=int(information.State),
                protect=int(information.Protect),
                kind=int(information.Type),
            )
            next_address = base + size
            if next_address <= address:
                break
            address = next_address


def package_full_name(reader: ProcessReader) -> str | None:
    length = wintypes.UINT(0)
    result = kernel32.GetPackageFullName(reader.handle, ctypes.byref(length), None)
    if result == APPMODEL_ERROR_NO_PACKAGE:
        return None
    if result != ERROR_INSUFFICIENT_BUFFER:
        return None
    buffer = ctypes.create_unicode_buffer(length.value)
    result = kernel32.GetPackageFullName(
        reader.handle,
        ctypes.byref(length),
        buffer,
    )
    return buffer.value if result == 0 else None


def file_version(path: str) -> str | None:
    ignored = wintypes.DWORD()
    size = version_dll.GetFileVersionInfoSizeW(path, ctypes.byref(ignored))
    if not size:
        return None
    buffer = ctypes.create_string_buffer(size)
    if not version_dll.GetFileVersionInfoW(path, 0, size, buffer):
        return None
    value = ctypes.c_void_p()
    length = wintypes.UINT()
    if not version_dll.VerQueryValueW(
        buffer,
        "\\",
        ctypes.byref(value),
        ctypes.byref(length),
    ):
        return None
    fixed = ctypes.cast(value, ctypes.POINTER(VS_FIXEDFILEINFO)).contents
    if fixed.dwSignature != 0xFEEF04BD:
        return None
    return ".".join(
        str(part)
        for part in (
            fixed.dwFileVersionMS >> 16,
            fixed.dwFileVersionMS & 0xFFFF,
            fixed.dwFileVersionLS >> 16,
            fixed.dwFileVersionLS & 0xFFFF,
        )
    )


def detect_package_version(reader: ProcessReader, module_path: str) -> str:
    full_name = package_full_name(reader)
    if full_name:
        match = re.search(r"_(\d+\.\d+\.\d+\.\d+)_", full_name)
        if match:
            return match.group(1)
    fallback = file_version(module_path)
    if fallback:
        return fallback
    raise DiscoveryError(
        "could not determine the package version; pass --package-version X.Y.Z.W"
    )


def parse_pe_sections(reader: ProcessReader, module: Module) -> list[PeSection]:
    header = reader.read(module.base, min(module.size, 0x1000))
    if len(header) < 0x40 or header[:2] != b"MZ":
        raise DiscoveryError("FH6 module does not have a valid DOS header")
    pe_offset = struct.unpack_from("<I", header, 0x3C)[0]
    minimum = pe_offset + 24
    if minimum > len(header):
        header = reader.read(module.base, min(module.size, minimum + 0x1000))
    if header[pe_offset : pe_offset + 4] != b"PE\x00\x00":
        raise DiscoveryError("FH6 module does not have a valid PE header")
    section_count = struct.unpack_from("<H", header, pe_offset + 6)[0]
    optional_size = struct.unpack_from("<H", header, pe_offset + 20)[0]
    section_table = pe_offset + 24 + optional_size
    table_end = section_table + section_count * 40
    if table_end > module.size:
        raise DiscoveryError("FH6 PE section table extends past the module")
    if table_end > len(header):
        header = reader.read(module.base, table_end)
    sections: list[PeSection] = []
    for index in range(section_count):
        offset = section_table + index * 40
        name = header[offset : offset + 8].split(b"\x00", 1)[0].decode(
            "ascii", errors="replace"
        )
        virtual_size, rva, raw_size = struct.unpack_from("<III", header, offset + 8)
        characteristics = struct.unpack_from("<I", header, offset + 36)[0]
        size = min(max(virtual_size, raw_size), max(0, module.size - rva))
        if rva < module.size and size:
            sections.append(PeSection(name, rva, size, characteristics))
    if not sections:
        raise DiscoveryError("FH6 PE image has no readable sections")
    return sections


def find_masked(data: bytes, pattern: Sequence[int | None]) -> Iterator[int]:
    if not pattern or len(data) < len(pattern):
        return
    first_index = next((i for i, value in enumerate(pattern) if value is not None), 0)
    first_value = pattern[first_index]
    if first_value is None:
        return
    start = 0
    while True:
        found = data.find(bytes((first_value,)), start + first_index)
        if found < 0:
            return
        candidate = found - first_index
        if candidate >= start and candidate + len(pattern) <= len(data):
            if all(
                expected is None or data[candidate + index] == expected
                for index, expected in enumerate(pattern)
            ):
                yield candidate
        start = max(start + 1, candidate + 1)


def address_in_executable_section(
    address: int,
    module: Module,
    sections: Sequence[PeSection],
) -> bool:
    rva = address - module.base
    return any(
        section.executable and section.rva <= rva < section.rva + section.size
        for section in sections
    )


def scan_remote_range(
    reader: ProcessReader,
    base: int,
    size: int,
    needle: bytes,
) -> Iterator[int]:
    offset = 0
    overlap = max(len(needle) - 1, SCAN_OVERLAP_BYTES)
    while offset < size:
        requested = min(SCAN_CHUNK_BYTES, size - offset)
        data = reader.read_available(base + offset, requested)
        if data:
            search_from = 0
            while True:
                found = data.find(needle, search_from)
                if found < 0:
                    break
                yield base + offset + found
                search_from = found + 1
        if requested == size - offset:
            break
        advance = max(0x1000, requested - overlap)
        offset += advance


def read_inline_name(reader: ProcessReader, address: int, maximum: int = 24) -> str:
    data = reader.read(address, maximum)
    raw = data.split(b"\x00", 1)[0]
    return raw.decode("ascii", errors="replace")


def valid_follow_transform(data: bytes) -> bool:
    if len(data) != 64:
        return False
    transform = struct.unpack("<16f", data)
    if not all(math.isfinite(value) for value in transform):
        return False
    if (
        abs(transform[3] - 1.0) > 0.05
        or abs(transform[7]) > 0.05
        or abs(transform[11]) > 0.05
        or abs(transform[15]) > 0.05
    ):
        return False

    def dot(left: int, right: int) -> float:
        return sum(transform[left + i] * transform[right + i] for i in range(3))

    return (
        abs(dot(4, 4) - 1.0) < 0.03
        and abs(dot(8, 8) - 1.0) < 0.03
        and abs(dot(12, 12) - 1.0) < 0.03
        and abs(dot(4, 8)) < 0.03
        and abs(dot(4, 12)) < 0.03
        and abs(dot(8, 12)) < 0.03
    )


def recover_original_vtable(
    reader: ProcessReader,
    cloned_vtable: int,
    module: Module,
    sections: Sequence[PeSection],
    ignored_slots: Iterable[int],
    required_executable_slots: Iterable[int],
) -> int:
    """Recover an original MSVC vtable from the bridge's copied RTTI slot."""
    try:
        complete_object_locator = reader.read_pointer(cloned_vtable - 8)
    except DiscoveryError as error:
        raise DiscoveryError(
            f"outside-image vtable 0x{cloned_vtable:016X} has no readable "
            "negative RTTI slot"
        ) from error
    if not module.base <= complete_object_locator < module.base + module.size:
        raise DiscoveryError(
            f"outside-image vtable 0x{cloned_vtable:016X} does not contain "
            "an FH6 Complete Object Locator"
        )

    comparison_bytes = CLONE_COMPARISON_SLOTS * 8
    try:
        clone_entries = struct.unpack(
            f"<{CLONE_COMPARISON_SLOTS}Q",
            reader.read(cloned_vtable, comparison_bytes),
        )
    except DiscoveryError as error:
        raise DiscoveryError(
            f"could not read bridge vtable clone 0x{cloned_vtable:016X}"
        ) from error

    ignored = frozenset(ignored_slots)
    executable_slots = tuple(required_executable_slots)
    locator_bytes = struct.pack("<Q", complete_object_locator)
    matches: set[int] = set()
    for section in sections:
        if section.executable:
            continue
        for locator_address in scan_remote_range(
            reader,
            module.base + section.rva,
            section.size,
            locator_bytes,
        ):
            candidate = locator_address + 8
            if not module.base <= candidate < module.base + module.size:
                continue
            try:
                original_entries = struct.unpack(
                    f"<{CLONE_COMPARISON_SLOTS}Q",
                    reader.read(candidate, comparison_bytes),
                )
            except DiscoveryError:
                continue
            if any(
                original_entries[index] != clone_entries[index]
                for index in range(CLONE_COMPARISON_SLOTS)
                if index not in ignored
            ):
                continue
            if not all(
                address_in_executable_section(
                    original_entries[index], module, sections
                )
                for index in executable_slots
            ):
                continue
            matches.add(candidate)
    if not matches:
        raise DiscoveryError(
            f"outside-image vtable 0x{cloned_vtable:016X} did not match a "
            "validated FH6 original through its copied RTTI and untouched slots"
        )
    if len(matches) != 1:
        details = ", ".join(f"0x{address:016X}" for address in sorted(matches))
        raise DiscoveryError(
            f"vtable clone 0x{cloned_vtable:016X} matched multiple FH6 "
            f"originals: {details}"
        )
    return next(iter(matches))


def writable_private(region: MemoryRegion) -> bool:
    base_protection = region.protect & 0xFF
    return (
        region.state == MEM_COMMIT
        and region.kind == MEM_PRIVATE
        and base_protection in WRITABLE_PROTECTIONS
        and not region.protect & (PAGE_GUARD | PAGE_NOACCESS)
    )


def validate_registry_candidate(
    reader: ProcessReader,
    registry_base: int,
    module: Module,
    sections: Sequence[PeSection],
) -> tuple[CameraController, CameraController, CameraController]:
    expected_names = ("FollowCam", "FollowCam2", "DriverCam")
    controllers: list[CameraController] = []
    for index, expected_name in enumerate(expected_names):
        entry = registry_base + index * REGISTRY_STRIDE
        actual_name = read_inline_name(reader, entry)
        if actual_name != expected_name:
            raise DiscoveryError(
                f"registry name mismatch at 0x{entry:016X}: "
                f"expected {expected_name}, got {actual_name!r}"
            )
        object_address = reader.read_pointer(entry + REGISTRY_CONTROLLER_OFFSET)
        if not object_address or object_address % 8:
            raise DiscoveryError(f"{expected_name} has an invalid controller pointer")
        observed_vtable = reader.read_pointer(object_address)
        vtable_address = observed_vtable
        recovered_from_clone = False
        if not module.base <= vtable_address < module.base + module.size:
            ignored_slots = (
                (VTABLE_UPDATE_SLOT, 21)
                if expected_name.startswith("FollowCam")
                else (VTABLE_EFFECT_UPDATE_SLOT, VTABLE_UPDATE_SLOT, 56)
            )
            required_slots = (
                (4, VTABLE_UPDATE_SLOT, 21)
                if expected_name.startswith("FollowCam")
                else (4, VTABLE_EFFECT_UPDATE_SLOT, VTABLE_UPDATE_SLOT, 56)
            )
            vtable_address = recover_original_vtable(
                reader,
                observed_vtable,
                module,
                sections,
                ignored_slots,
                required_slots,
            )
            recovered_from_clone = True
        callback = reader.read_pointer(vtable_address + VTABLE_UPDATE_SLOT * 8)
        if not address_in_executable_section(callback, module, sections):
            raise DiscoveryError(
                f"{expected_name} slot-{VTABLE_UPDATE_SLOT} callback "
                f"0x{callback:016X} is not executable FH6 code"
            )
        controllers.append(
            CameraController(
                expected_name,
                entry,
                object_address,
                vtable_address,
                callback,
                recovered_from_clone,
            )
        )
    if controllers[0].update_callback != controllers[1].update_callback:
        raise DiscoveryError("FollowCam and FollowCam2 do not share slot 12")
    return controllers[0], controllers[1], controllers[2]


def discover_camera_registry(
    reader: ProcessReader,
    module: Module,
    sections: Sequence[PeSection],
    verbose: bool,
    exhaustive: bool = False,
) -> tuple[CameraController, CameraController, CameraController]:
    matches: dict[
        tuple[int, int, int],
        tuple[CameraController, CameraController, CameraController],
    ] = {}
    scanned_bytes = 0
    rejected = 0
    contract_rejections: list[str] = []
    expected_names = ("FollowCam", "FollowCam2", "DriverCam")
    for region in reader.regions():
        if not writable_private(region):
            continue
        scanned_bytes += region.size
        for address in scan_remote_range(reader, region.base, region.size, b"FollowCam\x00"):
            try:
                names = tuple(
                    read_inline_name(reader, address + index * REGISTRY_STRIDE)
                    for index in range(3)
                )
            except DiscoveryError:
                continue
            if names != expected_names:
                continue
            try:
                candidate = validate_registry_candidate(
                    reader, address, module, sections
                )
            except DiscoveryError as error:
                rejected += 1
                contract_rejections.append(
                    f"registry 0x{address:016X}: {error}"
                )
                continue
            key = tuple(item.object_address for item in candidate)
            matches[key] = candidate
            if not exhaustive:
                if verbose:
                    print(
                        f"  accepted first validated named registry after "
                        f"scanning {scanned_bytes / (1024 * 1024):.1f} MiB"
                    )
                return candidate
    if verbose:
        print(
            f"  scanned {scanned_bytes / (1024 * 1024):.1f} MiB of writable "
            f"private memory; rejected {rejected} name matches"
        )
    if not matches:
        if contract_rejections:
            raise DiscoveryError(contract_rejections[0])
        raise DiscoveryError(
            "the validated FollowCam/FollowCam2/DriverCam registry was not found. "
            "Load into free roam and ensure the new package is not being hooked "
            "by an already-recognized profile."
        )
    if len(matches) != 1:
        details = ", ".join(
            f"0x{candidate[0].registry_entry:016X}" for candidate in matches.values()
        )
        raise DiscoveryError(
            f"found {len(matches)} distinct validated camera registries ({details})"
        )
    return next(iter(matches.values()))


def follow_transform_is_valid(
    reader: ProcessReader,
    follow2: CameraController,
) -> bool:
    try:
        current_object = reader.read_pointer(
            follow2.registry_entry + REGISTRY_CONTROLLER_OFFSET
        )
        if current_object != follow2.object_address:
            raise DiscoveryError(
                "FollowCam2 controller changed while waiting; rerun the scanner"
            )
        transform = reader.read(
            follow2.object_address + FOLLOW_TRANSFORM_OFFSET,
            64,
        )
    except DiscoveryError:
        return False
    return valid_follow_transform(transform)


def wait_for_follow_transform(
    reader: ProcessReader,
    follow2: CameraController,
    timeout_seconds: float,
) -> None:
    if follow_transform_is_valid(reader, follow2):
        print(f"  FollowCam2 +0x{FOLLOW_TRANSFORM_OFFSET:X} transform validated")
        return
    print()
    print("Far Chase layout validation")
    print("  Switch to FH6 and select Far Chase (FollowCam2).")
    print("  Waiting for its padded transform to become active...")
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        current_object = reader.read_pointer(
            follow2.registry_entry + REGISTRY_CONTROLLER_OFFSET
        )
        if current_object != follow2.object_address:
            raise DiscoveryError(
                "FollowCam2 controller changed while waiting; rerun the scanner"
            )
        if follow_transform_is_valid(reader, follow2):
            print(f"  FollowCam2 +0x{FOLLOW_TRANSFORM_OFFSET:X} transform validated")
            return
        time.sleep(0.05)
    raise DiscoveryError(
        f"FollowCam2 did not expose a valid padded transform at "
        f"+0x{FOLLOW_TRANSFORM_OFFSET:X} within {timeout_seconds:.0f}s. "
        "If Far Chase was active, its object layout may have changed."
    )


def scan_state_signature(
    reader: ProcessReader,
    module: Module,
    sections: Sequence[PeSection],
) -> list[int]:
    candidates: set[int] = set()
    signature_size = len(STATE_SIGNATURE)
    for section in sections:
        if not section.executable:
            continue
        offset = 0
        while offset < section.size:
            requested = min(SCAN_CHUNK_BYTES, section.size - offset)
            data = reader.read_available(module.base + section.rva + offset, requested)
            for match in find_masked(data, STATE_SIGNATURE):
                instruction = module.base + section.rva + offset + match
                displacement = struct.unpack_from("<i", data, match + 2)[0]
                target = instruction + 6 + displacement
                if module.base <= target < module.base + module.size:
                    try:
                        value = reader.read_byte(target)
                    except DiscoveryError:
                        continue
                    if value in (0, 1):
                        candidates.add(target)
            if requested == section.size - offset:
                break
            offset += max(1, requested - (signature_size - 1))
    if not candidates:
        raise DiscoveryError(
            "the race-state write signature was not found. Stop here: the code "
            "shape changed and needs narrow investigation before updating the profile."
        )
    return sorted(candidates)


@dataclass
class StateTracker:
    address: int
    stable_value: int | None = None
    pending_value: int | None = None
    pending_count: int = 0
    armed: bool = False
    expected: int = 1
    cycles: int = 0
    eliminated: bool = False

    def observe(self, value: int, required_stable_samples: int = 3) -> bool:
        if value not in (0, 1):
            self.eliminated = True
            return False
        if value == self.pending_value:
            self.pending_count += 1
        else:
            self.pending_value = value
            self.pending_count = 1
        if self.pending_count < required_stable_samples or value == self.stable_value:
            return False
        self.stable_value = value
        if not self.armed:
            if value == 1:
                self.armed = True
                self.expected = 0
                return True
            return False
        if value != self.expected:
            self.eliminated = True
            return False
        if value == 0:
            self.expected = 1
        else:
            self.cycles += 1
            self.expected = 0
        return True


def validate_state_transitions(
    reader: ProcessReader,
    candidates: Sequence[int],
    cycles: int,
    timeout_seconds: float,
) -> int:
    trackers = [StateTracker(address) for address in candidates]
    print()
    print("Race-state validation")
    print("  Return to FH6 and make sure driving gameplay is active.")
    print(f"  Then pause and unpause {cycles} complete times.")
    print("  Monitoring is read-only and starts now; no keypress is required.")
    deadline = time.monotonic() + timeout_seconds
    last_progress: tuple[int, bool] | None = None
    while time.monotonic() < deadline:
        active = 0
        for tracker in trackers:
            if tracker.eliminated:
                continue
            try:
                value = reader.read_byte(tracker.address)
            except DiscoveryError:
                tracker.eliminated = True
                continue
            tracker.observe(value)
            if not tracker.eliminated:
                active += 1
        completed = [tracker for tracker in trackers if tracker.cycles >= cycles]
        if completed:
            if len(completed) != 1:
                addresses = ", ".join(
                    f"0x{tracker.address:016X}" for tracker in completed
                )
                raise DiscoveryError(
                    f"race-state validation remained ambiguous: {addresses}"
                )
            print(f"  verified {cycles}/{cycles} pause cycles")
            return completed[0].address
        if active == 0:
            raise DiscoveryError("all race-state candidates failed Boolean transitions")
        maximum_cycles = max(tracker.cycles for tracker in trackers if not tracker.eliminated)
        any_armed = any(tracker.armed for tracker in trackers if not tracker.eliminated)
        progress = (maximum_cycles, any_armed)
        if progress != last_progress:
            if not any_armed:
                print("  waiting for active gameplay (state 1)...")
            elif maximum_cycles == 0:
                print("  active gameplay detected; waiting for first pause...")
            else:
                print(f"  verified {maximum_cycles}/{cycles} pause cycles")
            last_progress = progress
        time.sleep(0.05)
    progress = max((tracker.cycles for tracker in trackers), default=0)
    raise DiscoveryError(
        f"timed out after {timeout_seconds:.0f}s with {progress}/{cycles} "
        "verified pause cycles"
    )


def discover_stereo_layout(reader: ProcessReader, module: Module,
                           sections: Sequence[PeSection], driver: CameraController) -> tuple[int, int, int]:
    """Validate both position reads and uniquely locate their assembly caller."""
    getter = reader.read_pointer(driver.vtable_address + 0x1C0)
    if not address_in_executable_section(getter, module, sections):
        raise DiscoveryError("Driver position getter is not executable game code")
    code = reader.read(getter, 47)
    world = struct.unpack_from("<I", code, 3)[0]
    if not 0x20 <= world <= 0x1000 or world % 8:
        raise DiscoveryError("Driver world-position layout is unsupported")
    expected = bytearray()
    for axis in range(4):
        expected += b"\x48\x8b\x81" + struct.pack("<I", world + axis * 8)
        expected += b"\x48\x89\x02" if axis == 0 else b"\x48\x89\x42" + bytes([axis * 8])
    expected += b"\x48\x8b\xc2\xc3"
    if code != expected:
        raise DiscoveryError("Driver position getter instruction shape changed")
    update = reader.read(driver.update_callback, 0xC6)
    for axis, operand in enumerate((0x9F, 0x87, 0x97, 0x8F)):
        load = bytes((0xF2, 0x0F, 0x10, operand)) + struct.pack("<I", world + axis * 8)
        if load not in update:
            raise DiscoveryError("Driver view and position getter disagree on world-position layout")
    # Keep this verified sequence in sync with discover_fh6_stereo_layout.
    pattern = tuple(None if token == "??" else int(token, 16) for token in
        "4C 8B 03 48 8D 55 A0 48 8B CB 48 8D B3 20 03 00 00 4C 8B F0 41 FF 50 60 48 8B CB 0F 10 00 0F 11 06 0F 10 48 10 0F 11 4E 10 0F 10 40 20 0F 11 46 20 0F 10 48 30 48 8B 03 0F 11 4E 30 FF 90 A8 00 00 00 48 8B D6 48 8D 4C 24 60 F3 0F 11 83 60 03 00 00 E8 ?? ?? ?? ?? 48 8B 03 48 8D 54 24 20 48 8B CB FF 90 C0 01 00 00".split())
    callers = set()
    for section in sections:
        if not section.executable:
            continue
        offset = 0
        while offset < section.size:
            size = min(SCAN_CHUNK_BYTES, section.size - offset)
            if size < len(pattern):
                break
            data = reader.read(module.base + section.rva + offset, size)
            callers.update(section.rva + offset + i + len(pattern)
                           for i in find_masked(data, pattern))
            if offset + size >= section.size:
                break
            offset += size - len(pattern) + 1
    if len(callers) != 1:
        raise DiscoveryError(f"Expected one stereo camera assembly caller, found {len(callers)}")
    return getter - module.base, callers.pop(), world

def extract_current_layout_fields(profile_source: Path) -> list[int] | None:
    try:
        text = profile_source.read_text(encoding="utf-8")
    except OSError:
        return None
    pattern = re.compile(
        r"\{\s*L\"[^\"]+\"\s*,\s*0x[0-9A-Fa-f]+U\s*,"
        r"\s*\{\s*0x[0-9A-Fa-f]+U\s*,\s*0x[0-9A-Fa-f]+U\s*\}\s*,"
        r"\s*0x[0-9A-Fa-f]+U\s*,(?P<tail>"
        r"(?:\s*0x[0-9A-Fa-f]+U\s*,){13})"
        r"(?:(?:\s*0x[0-9A-Fa-f]+U\s*,){3})?\s*\}",
        re.DOTALL,
    )
    match = pattern.search(text)
    if not match:
        return None
    return [int(token, 16) for token in re.findall(r"0x([0-9A-Fa-f]+)U", match["tail"])]


def format_profile_entry(result: AddressResult, layout_fields: Sequence[int]) -> str:
    lines = [
        "    {",
        f'        L"{result.package_version}",',
        f"        0x{result.driver_vtable_rva:08X}U,",
        (
            f"        {{0x{result.follow_vtable_rva:08X}U, "
            f"0x{result.follow2_vtable_rva:08X}U}},"
        ),
        f"        0x{result.race_state_rva:08X}U,",
    ]
    lines.extend(f"        0x{value:X}U," for value in layout_fields)
    lines.extend(f"        0x{value:X}U," for value in (
        result.driver_position_getter_rva, result.driver_position_consumer_return_rva,
        result.driver_world_position_offset))
    lines.append("    },")
    return "\n".join(lines)


def print_result(result: AddressResult, profile_source: Path) -> None:
    print()
    print("Discovery complete")
    print(f"  Package:    {result.package_version}")
    print(f"  PID:        {result.process_id}")
    print(f"  Module:     0x{result.module_base:016X} (size 0x{result.module_size:X})")
    print(f"  DriverCam:  0x{result.driver_vtable_rva:08X}")
    print(f"  FollowCam:  0x{result.follow_vtable_rva:08X}")
    print(f"  FollowCam2: 0x{result.follow2_vtable_rva:08X}")
    print(f"  State byte: 0x{result.race_state_rva:08X}")
    print(f"  Position getter: 0x{result.driver_position_getter_rva:08X}")
    print(f"  Position caller return: 0x{result.driver_position_consumer_return_rva:08X}")
    print(f"  World position offset: 0x{result.driver_world_position_offset:X}")
    layout = extract_current_layout_fields(profile_source)
    if layout is None:
        print("\nCould not clone layout fields from fh6_driver_profile.cpp.")
        print("Use the discovered values above; do not guess the remaining object offsets.")
        return
    print("\nReady-to-paste profile entry")
    print("  The remaining object-layout fields are cloned from the current first profile.")
    print(format_profile_entry(result, layout))


def choose_process_id(process_name: str, requested: int | None) -> int:
    if requested is not None:
        return requested
    matches = process_ids_named(process_name)
    if not matches:
        raise DiscoveryError(
            f"{process_name} is not running. Launch FH6 and load into free roam first."
        )
    if len(matches) > 1:
        raise DiscoveryError(
            f"multiple {process_name} processes found: {matches}; pass --pid"
        )
    return matches[0]


def build_argument_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Read the running FH6 process and discover the four version-specific "
            "camera profile RVAs. The tool never writes to or controls the game."
        )
    )
    parser.add_argument(
        "--process-name",
        default="ForzaHorizon6.exe",
        help="target executable name (default: %(default)s)",
    )
    parser.add_argument("--pid", type=int, help="use an explicit FH6 process ID")
    parser.add_argument(
        "--package-version",
        help="override package version detection (X.Y.Z.W)",
    )
    parser.add_argument(
        "--state-cycles",
        type=int,
        default=5,
        help="pause/unpause cycles required to validate the state byte (default: 5)",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=180.0,
        help="seconds allowed for pause/unpause validation (default: 180)",
    )
    parser.add_argument(
        "--json",
        type=Path,
        metavar="PATH",
        help="also write the validated result to a JSON file",
    )
    parser.add_argument(
        "--exhaustive-registry-scan",
        action="store_true",
        help=(
            "continue scanning all writable private memory after finding a "
            "validated named registry (slow diagnostic mode)"
        ),
    )
    parser.add_argument("--verbose", action="store_true")
    return parser


def run(arguments: argparse.Namespace) -> AddressResult:
    require_windows_x64()
    if arguments.state_cycles < 1:
        raise DiscoveryError("--state-cycles must be at least 1")
    if arguments.timeout <= 0:
        raise DiscoveryError("--timeout must be positive")
    process_id = choose_process_id(arguments.process_name, arguments.pid)
    module = main_module_for_process(process_id, arguments.process_name)
    print(f"FH6 PID {process_id}; module base 0x{module.base:016X}")
    with ProcessReader(process_id) as reader:
        package_version_value = arguments.package_version or detect_package_version(
            reader, module.path
        )
        if not re.fullmatch(r"\d+\.\d+\.\d+\.\d+", package_version_value):
            raise DiscoveryError("package version must have the form X.Y.Z.W")
        print(f"Package version: {package_version_value}")
        sections = parse_pe_sections(reader, module)
        print("Scanning the named camera registry...")
        follow, follow2, driver = discover_camera_registry(
            reader,
            module,
            sections,
            arguments.verbose,
            arguments.exhaustive_registry_scan,
        )
        for camera in (follow, follow2, driver):
            recovery = " recovered-from-clone" if camera.recovered_from_clone else ""
            print(
                f"  {camera.name:<10} object=0x{camera.object_address:016X} "
                f"vtable RVA=0x{camera.vtable_address - module.base:08X}"
                f"{recovery}"
            )
        wait_for_follow_transform(reader, follow2, arguments.timeout)
        print("Validating stereo position getter and final camera assembly...")
        getter, consumer, world = discover_stereo_layout(reader, module, sections, driver)
        print("Scanning executable sections for the race-state write signature...")
        state_candidates = scan_state_signature(reader, module, sections)
        print(
            "  candidate(s): "
            + ", ".join(f"0x{address - module.base:08X}" for address in state_candidates)
        )
        state_address = validate_state_transitions(
            reader,
            state_candidates,
            arguments.state_cycles,
            arguments.timeout,
        )
        return AddressResult(
            package_version=package_version_value,
            process_id=process_id,
            module_base=module.base,
            module_size=module.size,
            driver_vtable_rva=driver.vtable_address - module.base,
            follow_vtable_rva=follow.vtable_address - module.base,
            follow2_vtable_rva=follow2.vtable_address - module.base,
            race_state_rva=state_address - module.base,
            driver_position_getter_rva=getter,
            driver_position_consumer_return_rva=consumer,
            driver_world_position_offset=world,
        )


def main(argv: Sequence[str] | None = None) -> int:
    arguments = build_argument_parser().parse_args(argv)
    try:
        result = run(arguments)
        repository_root = Path(__file__).resolve().parent.parent
        profile_source = repository_root / "src" / "core" / "fh6_driver_profile.cpp"
        print_result(result, profile_source)
        if arguments.json:
            arguments.json.write_text(
                json.dumps(result.as_dict(), indent=2) + "\n",
                encoding="utf-8",
            )
            print(f"\nWrote {arguments.json}")
        return 0
    except KeyboardInterrupt:
        print("\nCancelled.", file=sys.stderr)
        return 130
    except DiscoveryError as error:
        print(f"\nERROR: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
