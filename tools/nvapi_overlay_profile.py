"""
Per-application NVIDIA overlay switch for Veyla and its test tools.

Creates a DRS profile named "Veyla (overlay off)" containing the given
executables and sets the documented per-profile setting 0x809D5F60 to
0x10000000 ("do not inject the NVIDIA overlay into these applications").
It never touches the global overlay switch or any other application profile.

Usage:
    python tools/nvapi_overlay_profile.py add <exe> [<exe> ...]
    python tools/nvapi_overlay_profile.py remove
    python tools/nvapi_overlay_profile.py show <exe>

SaveSettings may need an elevated terminal (UAC). Reads do not.
"""

from __future__ import annotations

import ctypes
import os
import sys
from ctypes import (
    POINTER,
    Structure,
    Union,
    WINFUNCTYPE,
    byref,
    c_int,
    c_uint8,
    c_uint16,
    c_uint32,
    c_void_p,
)

NVAPI_PATH = r"C:\Windows\System32\nvapi64.dll"
PROFILE_NAME = "Veyla (overlay off)"
OVERLAY_SETTING_ID = 0x809D5F60
OVERLAY_DISABLED = 0x10000000

NVAPI_OK = 0
NVAPI_PROFILE_NOT_FOUND = -163
NVAPI_EXECUTABLE_NOT_FOUND = -161
NVAPI_EXECUTABLE_ALREADY_IN_PROFILE = -162
NVAPI_SETTING_NOT_FOUND = -165

NvAPI_UnicodeString = c_uint16 * 2048

FUNC = {
    "NvAPI_Initialize": 0x0150E828,
    "NvAPI_Unload": 0xD22BDD7E,
    "NvAPI_DRS_CreateSession": 0x0694D52E,
    "NvAPI_DRS_DestroySession": 0xDAD9CFF8,
    "NvAPI_DRS_LoadSettings": 0x375DBD6B,
    "NvAPI_DRS_SaveSettings": 0xFCBC7E14,
    "NvAPI_DRS_SetSetting": 0x577DD202,
    "NvAPI_DRS_GetSetting": 0x73BF8338,
    "NvAPI_DRS_CreateProfile": 0xCC176068,
    "NvAPI_DRS_DeleteProfile": 0x17093206,
    "NvAPI_DRS_FindProfileByName": 0x7E4A9A0B,
    "NvAPI_DRS_GetProfileInfo": 0x61CD6FD6,
    "NvAPI_DRS_CreateApplication": 0x4347A9DE,
    "NvAPI_DRS_FindApplicationByName": 0xEEE566B2,
}


class NVDRS_BINARY(Structure):
    _fields_ = [("valueLength", c_uint32), ("valueData", c_uint8 * 4096)]


class NVDRS_VALUE(Union):
    _fields_ = [
        ("u32Value", c_uint32),
        ("binaryValue", NVDRS_BINARY),
        ("wszValue", NvAPI_UnicodeString),
    ]


class NVDRS_SETTING(Structure):
    _fields_ = [
        ("version", c_uint32),
        ("settingName", NvAPI_UnicodeString),
        ("settingId", c_uint32),
        ("settingType", c_int),
        ("settingLocation", c_int),
        ("isCurrentPredefined", c_uint32),
        ("isPredefinedValid", c_uint32),
        ("predefinedValue", NVDRS_VALUE),
        ("currentValue", NVDRS_VALUE),
    ]


class NVDRS_PROFILE(Structure):
    _fields_ = [
        ("version", c_uint32),
        ("profileName", NvAPI_UnicodeString),
        ("gpuSupport", c_uint32),
        ("isPredefined", c_uint32),
        ("numOfApps", c_uint32),
        ("numOfSettings", c_uint32),
    ]


class NVDRS_APPLICATION_V4(Structure):
    _fields_ = [
        ("version", c_uint32),
        ("isPredefined", c_uint32),
        ("appName", NvAPI_UnicodeString),
        ("userFriendlyName", NvAPI_UnicodeString),
        ("launcher", NvAPI_UnicodeString),
        ("fileInFolder", NvAPI_UnicodeString),
        ("flags", c_uint32),
        ("commandLine", NvAPI_UnicodeString),
    ]


SETTING_VER = ctypes.sizeof(NVDRS_SETTING) | (1 << 16)
PROFILE_VER = ctypes.sizeof(NVDRS_PROFILE) | (1 << 16)
APPLICATION_VER = ctypes.sizeof(NVDRS_APPLICATION_V4) | (4 << 16)


def set_ustr(buf, text: str) -> None:
    ctypes.memset(buf, 0, ctypes.sizeof(buf))
    for i, ch in enumerate(text[:2047]):
        buf[i] = ord(ch)


def read_ustr(buf) -> str:
    out = []
    for code in buf:
        if not code:
            break
        out.append(chr(code))
    return "".join(out)


class Api:
    def __init__(self):
        dll = ctypes.WinDLL(NVAPI_PATH)
        query = dll.nvapi_QueryInterface
        query.restype = c_void_p
        query.argtypes = [c_uint32]
        self.addr = {name: query(fid) for name, fid in FUNC.items()}
        missing = [name for name, addr in self.addr.items() if not addr]
        if missing:
            raise RuntimeError("NVAPI missing: " + ", ".join(missing))

    def fn(self, name, restype, *argtypes):
        return WINFUNCTYPE(restype, *argtypes)(self.addr[name])


class Session:
    def __init__(self, api: Api):
        self.api = api
        self.handle = c_void_p()
        self.initialized = False

    def __enter__(self):
        if self.api.fn("NvAPI_Initialize", c_int)() != NVAPI_OK:
            raise RuntimeError("NvAPI_Initialize failed")
        self.initialized = True
        if (
            self.api.fn(
                "NvAPI_DRS_CreateSession", c_int, POINTER(c_void_p)
            )(byref(self.handle))
            != NVAPI_OK
        ):
            raise RuntimeError("DRS CreateSession failed")
        if (
            self.api.fn("NvAPI_DRS_LoadSettings", c_int, c_void_p)(self.handle)
            != NVAPI_OK
        ):
            raise RuntimeError("DRS LoadSettings failed")
        return self

    def save(self):
        status = self.api.fn("NvAPI_DRS_SaveSettings", c_int, c_void_p)(
            self.handle
        )
        if status != NVAPI_OK:
            raise RuntimeError(
                f"DRS SaveSettings failed ({status}); run this elevated"
            )

    def __exit__(self, *exc):
        try:
            if self.handle:
                self.api.fn("NvAPI_DRS_DestroySession", c_int, c_void_p)(
                    self.handle
                )
        finally:
            if self.initialized:
                self.api.fn("NvAPI_Unload", c_int)()
        return False


def find_profile(api: Api, session: Session, name: str):
    buf = NvAPI_UnicodeString()
    set_ustr(buf, name)
    handle = c_void_p()
    status = api.fn(
        "NvAPI_DRS_FindProfileByName",
        c_int,
        c_void_p,
        NvAPI_UnicodeString,
        POINTER(c_void_p),
    )(session.handle, buf, byref(handle))
    if status == NVAPI_OK:
        return handle
    if status == NVAPI_PROFILE_NOT_FOUND:
        return None
    raise RuntimeError(f"FindProfileByName failed ({status})")


def create_profile(api: Api, session: Session):
    profile = NVDRS_PROFILE()
    profile.version = PROFILE_VER
    set_ustr(profile.profileName, PROFILE_NAME)
    profile.gpuSupport = 1  # GeForce
    handle = c_void_p()
    status = api.fn(
        "NvAPI_DRS_CreateProfile",
        c_int,
        c_void_p,
        POINTER(NVDRS_PROFILE),
        POINTER(c_void_p),
    )(session.handle, byref(profile), byref(handle))
    if status != NVAPI_OK:
        raise RuntimeError(f"CreateProfile failed ({status})")
    return handle


def set_overlay(api: Api, session: Session, profile):
    setting = NVDRS_SETTING()
    setting.version = SETTING_VER
    setting.settingId = OVERLAY_SETTING_ID
    setting.settingType = 0  # NVDRS_DWORD_TYPE
    setting.currentValue.u32Value = OVERLAY_DISABLED
    status = api.fn(
        "NvAPI_DRS_SetSetting",
        c_int,
        c_void_p,
        c_void_p,
        POINTER(NVDRS_SETTING),
    )(session.handle, profile, byref(setting))
    if status != NVAPI_OK:
        raise RuntimeError(f"SetSetting(0x{OVERLAY_SETTING_ID:08X}) failed ({status})")


def add_application(api: Api, session: Session, profile, exe: str):
    full = os.path.abspath(exe)
    app = NVDRS_APPLICATION_V4()
    app.version = APPLICATION_VER
    set_ustr(app.appName, full)
    set_ustr(app.userFriendlyName, os.path.basename(full))
    status = api.fn(
        "NvAPI_DRS_CreateApplication",
        c_int,
        c_void_p,
        c_void_p,
        POINTER(NVDRS_APPLICATION_V4),
    )(session.handle, profile, byref(app))
    if status in (NVAPI_OK, NVAPI_EXECUTABLE_ALREADY_IN_PROFILE):
        print(f"  app: {full}")
        return
    if status == NVAPI_EXECUTABLE_NOT_FOUND:
        raise RuntimeError(
            f"CreateApplication could not resolve {full} (does the file exist?)"
        )
    raise RuntimeError(f"CreateApplication({full}) failed ({status})")


def command_add(paths):
    api = Api()
    with Session(api) as session:
        profile = find_profile(api, session, PROFILE_NAME)
        if profile is None:
            profile = create_profile(api, session)
            print(f"created profile '{PROFILE_NAME}'")
        else:
            print(f"using existing profile '{PROFILE_NAME}'")
        set_overlay(api, session, profile)
        for path in paths:
            add_application(api, session, profile, path)
        session.save()
    print("saved. The overlay will be off for these executables on their next launch.")


def command_remove():
    api = Api()
    with Session(api) as session:
        profile = find_profile(api, session, PROFILE_NAME)
        if profile is None:
            print(f"profile '{PROFILE_NAME}' is not present")
            return
        status = api.fn("NvAPI_DRS_DeleteProfile", c_int, c_void_p, c_void_p)(
            session.handle, profile
        )
        if status != NVAPI_OK:
            raise RuntimeError(f"DeleteProfile failed ({status})")
        session.save()
    print(f"removed profile '{PROFILE_NAME}'")


def command_show(paths):
    api = Api()
    with Session(api) as session:
        for path in paths:
            full = os.path.abspath(path)
            buf = NvAPI_UnicodeString()
            set_ustr(buf, full)
            profile = c_void_p()
            app = NVDRS_APPLICATION_V4()
            app.version = APPLICATION_VER
            status = api.fn(
                "NvAPI_DRS_FindApplicationByName",
                c_int,
                c_void_p,
                NvAPI_UnicodeString,
                POINTER(c_void_p),
                POINTER(NVDRS_APPLICATION_V4),
            )(session.handle, buf, byref(profile), byref(app))
            if status != NVAPI_OK:
                print(f"{full}: no profile ({status})")
                continue
            info = NVDRS_PROFILE()
            info.version = PROFILE_VER
            api.fn(
                "NvAPI_DRS_GetProfileInfo",
                c_int,
                c_void_p,
                c_void_p,
                POINTER(NVDRS_PROFILE),
            )(session.handle, profile, byref(info))
            setting = NVDRS_SETTING()
            setting.version = SETTING_VER
            get = api.fn(
                "NvAPI_DRS_GetSetting",
                c_int,
                c_void_p,
                c_void_p,
                c_uint32,
                POINTER(NVDRS_SETTING),
            )
            status = get(session.handle, profile, OVERLAY_SETTING_ID, byref(setting))
            value = setting.currentValue.u32Value if status == NVAPI_OK else None
            print(f"{full}: profile='{read_ustr(info.profileName)}' overlay_setting={value}")


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    action = argv[1].lower()
    try:
        if action == "add":
            if len(argv) < 3:
                print("add needs at least one exe path")
                return 1
            command_add(argv[2:])
        elif action == "remove":
            command_remove()
        elif action == "show":
            command_show(argv[2:])
        else:
            print(__doc__)
            return 1
    except Exception as exc:
        print(f"error: {exc}")
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
