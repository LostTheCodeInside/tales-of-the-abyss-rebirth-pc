"""Offline checks for this port's format 1 manifest. No schema download."""
import argparse
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = "recomplauncher.json"
RENDERER = "Display/Renderer"
# Cloud slots are positional. Append new locations, never reorder or reuse these.
SAVES = ["{install}/" + name for name in (
    "memcards", "memcards-jp", "savedata/SLUS-21386", "savedata/SLPS-25586",
    "achievements.json", "achievements.bak.json", "achievements.damaged.json",
    "heard-tracks-SLUS-21386.txt", "heard-tracks-SLPS-25586.txt")]


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique(items):
    obj = dict(items)
    require(len(items) == len(obj), "Duplicate JSON key")
    return obj


def source(path):
    return (ROOT / path).read_text(encoding="utf-8")


def check_packages(programs):
    require(programs == ["toa_launcher.exe", "toa_launcher", "Tales of the Abyss.app"], "start.program")
    win, linux, mac = (source("tools/package_release" + suffix)
                       for suffix in (".ps1", "_linux.sh", "_mac.sh"))
    binaries = re.search(r'^\$binFiles = (.*?)(?: #|$)', win, re.M)[1]
    for name in (programs[0], "toa.exe", "toa_jp.exe"):
        require(f'"{name}"' in binaries, name)
    install = re.search(r'^install -m 755 .*"\$stage/"', linux, re.M)[0]
    for name in (programs[1], "toa", "toa_jp"):
        require(f'/{name}"' in install, name)
    for name in (programs[2], "toa", "toa_jp"):
        require(re.search(r'^(ditto|cp) .*"\$stage/' + re.escape(name) + '"$', mac, re.M), name)
    require('\n$map["recomplauncher.json"] = Join-Path $root "recomplauncher.json"' in win, MANIFEST)
    for script, platform in ((linux, "linux"), (mac, "macos")):
        require(f'python3 tools/check_recomplauncher.py --package {platform} > "$stage/{MANIFEST}"' in script,
                platform)


def check_settings(rows):
    js = source("launcher/ui/js/settings.js")
    defaults = {f"{s}/{k}": v for s, k, v in re.findall(
        r'^\s*\{"(Display|Game|Input|Audio)", "(\w+)", "([^"]*)"\}', source("launcher/config.cpp"), re.M)}
    require(defaults.get("Game/Iso") == "", "Game/Iso")
    # Expand the page's row helpers in display order. The two filters share one row in our UI.
    groups = [
        ("Screen", "Display/Mode Display/Widescreen Display/Aspect Display/FrameRate Game/Field60 Display/FpsCounter Display/Vsync"),
        ("Graphics", "Display/Renderer Display/Scale Display/NativePresentSharp Display/FXAA Display/NativeTexUpscale "
                     "Display/NativeTexFilter Display/NativeAnisotropy Display/Anisotropy Display/NativeHdText "
                     "Display/TexturePack Display/TexturePrecache"),
        ("Game", "Game/SkipIntro Input/ButtonIcons Game/ExtraArtes Game/L2Switch Game/BattleSubs Game/AutosaveIcon"),
        ("Sound", "Audio/Mute Audio/MusicVolume Audio/EffectsVolume Audio/VoiceVolume Audio/MovieVolume"),
    ]
    keys = [(group, key) for group, names in groups for key in names.split()]
    require(type(rows) is list and len(rows) == len(keys), "settings count")
    options = dict(Mode="MODES", Widescreen="WIDESCREENS", Aspect="ASPECTS", Vsync="VSYNC",
                   NativeTexUpscale="TEX_UPSCALE", NativeTexFilter="TEX_FILTERS", Anisotropy="ANISOTROPY",
                   NativeAnisotropy="ANISOTROPY", ButtonIcons="BUTTON_ICONS", L2Switch="L2_SWITCH",
                   BattleSubs="BATTLE_SUBS")
    for row, (group, key) in zip(rows, keys):
        name = key.split("/")[1]
        dotted = key.replace("/", ".")
        require(key in defaults and dotted in js, key)
        label = row["label"]
        if name == "Scale":
            require(f"'label-Display.Scale' }}, '{label}'" in js, key)
        elif name in ("NativeAnisotropy", "Anisotropy"):
            require(f"row(anisotropyKey(), '{label}'" in js, key)
        else:
            require(re.search(r"(?:row|volumeRow)\('" + re.escape(dotted) + "', '" + re.escape(label) + "'", js), key)
        require(row["group"] == group and row["id"] == name.lower(), key)
        require(row["defaults"] == {key: defaults[key]}, key + " default")
        when = {}
        if name.startswith("Native"):
            when[RENDERER] = "native-vk"
        if name in ("FXAA", "Vsync", "Anisotropy", "TexturePrecache"):
            when[RENDERER] = "pcsx2"
        if name == "TexturePrecache":
            when["Display/TexturePack"] = "1"
        if name == "Aspect":
            when["Display/Widescreen"] = "off"
        if name.endswith("Volume"):
            when["Audio/Mute"] = "0"
        fields = {"id", "label", "group", "defaults", "slider" if name.endswith("Volume") else "choices"}
        if when:
            fields.add("when")
            require(row["when"] == when, key + " when")
        require(set(row) == fields, key + " fields")
        if "slider" in row:
            limits = re.search(r"min: '(\d+)', max: '(\d+)', step: '(\d+)'", js.split("function volumeRow(")[1])
            slider = row["slider"]
            require(slider == dict(key=key, min=int(limits[1]), max=int(limits[2]), step=int(limits[3]), format="%.0f")
                    and all(type(slider[k]) is int for k in ("min", "max", "step")), key)
            continue
        if name in options or name in ("FrameRate", "Renderer"):
            prefix = "const " + options[name] + " =" if name in options else "choiceGroup('" + dotted + "', current,"
            line = js.split(prefix, 1)[1].splitlines()[0]
            pairs = re.findall(r"\['([^']+)', '([^']+)'", line)
        elif name == "Scale":
            require("min: '1', max: '8', step: '1'" in js, key)
            pairs = [("auto", "Auto (monitor)")] + [(str(i), f"{i}×") for i in range(1, 9)]
        else:
            pairs = [("0", "Off"), ("1", "On")]
        require(pairs and row["choices"] == [{"label": text, "set": {key: value}} for value, text in pairs]
                and defaults[key] in dict(pairs), key + " choices")


def check(doc):
    require(set(doc) == {"format", "inputs", "start", "config", "settings", "saves"}, "top-level keys")
    require(type(doc["format"]) is int and doc["format"] == 1, "format")
    require(type(doc["inputs"]) is list and len(doc["inputs"]) == 1, "inputs")
    game = doc["inputs"][0]
    require(set(game) == {"id", "label", "help", "formats", "check"} and game["id"] == "game" and
            all(isinstance(game[k], str) and game[k] for k in ("label", "help")), "game")
    require(game["formats"] == [{"type": "file", "extensions": ["iso"]}] and
            game["check"] == {"iso9660": "SYSTEM.CNF", "ids": ["SLUS-21386", "SLPS-25586"]}, "disc check")
    programs = doc["start"]["program"]
    check_packages(programs)
    require(doc["start"] == dict(program=programs, args=["--play", "{input:game}"], opens="game"), "start")
    require(doc["config"] == [dict(id="main", format="ini", file=[{"path": "{install}/toa.ini"}])], "config")
    require(doc["saves"] == SAVES, "save locations or order")
    check_settings(doc["settings"])


def package(doc, platform):
    # These releases only ship Native Vulkan. No tests against undocumented SDK platform names.
    if platform == "windows":
        return doc
    rows = []
    for row in doc["settings"]:
        key, = row["defaults"]
        renderer = row.get("when", {}).get(RENDERER)
        if key == RENDERER or renderer == "pcsx2" or (platform == "macos" and key == "Display/TexturePack"):
            continue
        if renderer == "native-vk":
            del row["when"]
        if key == "Display/NativeTexUpscale":
            row["choices"] = [c for c in row["choices"] if c["set"][key] != "esrgan"]
        rows.append(row)
    doc["settings"] = rows
    return doc


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", choices=["windows", "linux", "macos"])
    args = parser.parse_args()
    doc = json.loads(source(MANIFEST), object_pairs_hook=unique)
    check(doc)
    if args.package:
        print(json.dumps(package(doc, args.package), indent=2))
    else:
        print(f"OK: {len(doc['settings'])} settings, {len(SAVES)} save locations, three packages")
