#!/usr/bin/env python3
"""The HUD Plus menu (plugin/HUDPlus.xml, HUDPlus.manifest) against src/hudplus_plugin_ids.h and src/hudplus_plugin.cpp:
every raAction is registered by the plugin, every component's action and model exists, the radio buttons are the shift
points the plugin writes, and the connector id is not one of the apps already on the car.

    python3 -I tests/test_plugin.py plugin/HUDPlus.xml plugin/HUDPlus.manifest src/hudplus_plugin_ids.h src/hudplus_plugin.cpp
"""
import re
import sys
import xml.etree.ElementTree as ET

fails = checks = 0


def check(ok, msg):
    global fails, checks
    checks += 1
    if not ok:
        fails += 1
        print("FAIL", msg)


def main(xml_path, manifest_path, ids_path, cpp_path):
    header = open(ids_path).read()
    ids = {k: v for k, v in re.findall(r"#define (SLP_\w+) (\d+)", header)}
    ids = {k: int(v) for k, v in ids.items()}
    cpp = open(cpp_path).read()

    root = ET.parse(xml_path).getroot()
    app = root.find("pluginApp")
    check(app is not None and app.get("applicationType") == "VehicleInformation", "a My Vehicle app")
    check(app.get("text") == "HUD Plus", "HUD Plus menu name")
    actions = {int(a.get("id")): a for a in app.find("actions")}
    ra = {i for i, a in actions.items() if a.tag == "raAction"}
    hmi = {i: int(a.get("target")) for i, a in actions.items() if a.tag == "hmiAction"}
    models = {int(m.get("id")): m.tag for m in app.find("models")}
    states = {int(s.get("id")): s for s in app.find("hmiStates")}
    check(states[100].get("text") == "HUD Plus", "HUD Plus page title")
    first = states[100].find("components")[0]
    check(first.get("text") == "HUD+ Enable" and int(first.get("action")) == ids["SLP_ACT_ON"],
          "HUD+ Enable is the first setting and uses the existing enable action")
    shift = states[100].find("components")[1]
    check(shift.tag == "checkbox" and shift.get("text") == "Shift Indicator"
          and int(shift.get("action")) == ids["SLP_ACT_SHIFT_INDICATOR"]
          and int(shift.get("model")) == ids["SLP_MODEL_SHIFT_INDICATOR"],
          "Shift Indicator is directly below HUD+ Enable")
    night = states[100].find("components/checkbox[@text='Night mode']")
    check(night is not None and int(night.get("action")) == ids["SLP_ACT_NIGHT"]
          and int(night.get("model")) == ids["SLP_MODEL_NIGHT"], "Night mode has its own checkbox")
    about, version = list(states[100].find("components"))[-2:]
    check(about.get("text") == "About" and hmi.get(int(about.get("action"))) == 300,
          "About opens the project details from the penultimate row")
    check(version.tag == "label" and re.fullmatch(r"V\d+\.\d+\.\d+", version.get("text", "")),
          "the last row is the version label")
    worker_version = re.search(r'#define SLP_VERSION "(\d+\.\d+\.\d+)"', header)
    check(worker_version is not None and version.get("text") == "V" + worker_version[1],
          "the iDrive menu and worker have the same version")
    about_state = states[300]
    check(about_state.get("parentId") == "100", "the About page returns to the main menu")
    check(about_state.find("./properties/property[@id='24'][@value='3']") is not None,
          "the About page uses the wide iDrive layout")
    about_rows = [label.get("text", "") for label in about_state.findall("./components/label")]
    check(about_rows == ["HUD Plus for BMW ID6", "Developed by LeongKY"],
          "About shows the ID6 title and contributor")
    rev_row = states[100].find("components/radiobutton[@id='155']")
    check(rev_row is None, "the rev band is not a main menu setting")
    check(states[100].find("components/radiobutton[@id='156']") is None, "the obsolete tire screen row is hidden")
    display_action = ids["SLP_ACT_DISPLAY_TYPE"]
    display_button = states[100].find(f"components/button[@action='{display_action}']")
    check(display_button is not None and display_button.get("text") == "HUD Style",
          "the main menu has a HUD Style button")
    display = states[hmi[display_action]]
    check(display.get("parentId") == "100" and display.get("text") == "HUD Style",
          "the HUD Style page returns to the main menu")
    choices = display.findall("components/button")
    thumbnails = display.findall("components/image")
    captions = display.findall("components/label")
    check([int(c.get("action")) for c in choices] == [ids["SLP_ACT_SCR_REV"], ids["SLP_ACT_SCR_MINIMAL"]],
          "Rev band and Minimal are the selectable styles")
    check([c.get("text") for c in captions] == ["Rev band", "Minimal"], "the tiles have the style names")
    check(len(thumbnails) == 2 and all(models.get(int(c.get("model"))) == "imageIdModel" for c in thumbnails),
          "the tiles each have a thumbnail")
    for index, components in enumerate(zip(choices, thumbnails, captions)):
        tile, image, name = (
            {p.get("id"): int(p.get("value")) for p in c.findall("properties/property")
             if p.get("id") in ("9", "10", "20", "21")}
            for c in components
        )
        check(tile["20"] == 48 + index * 456 and tile["9"] == 432 and tile["21"] + tile["10"] <= 540,
              "the tile uses one of three equally spaced columns")
        check(2 * (image["20"] - tile["20"]) + image["9"] == tile["9"]
              and tile["21"] <= image["21"] < image["21"] + image["10"] <= name["21"]
              and name["21"] + name["10"] <= tile["21"] + tile["10"],
              "the artwork is centred above the caption inside the tile")
    image_ids = {model.get("imageId") for model in app.findall("models/imageIdModel")}
    check(image_ids == {"55001", "55002"}, "the two styles have separate image resources")

    entry = app.find("entryButton")
    check(int(entry.get("action")) in hmi and hmi[int(entry.get("action"))] in states, "the entry opens a state")
    for i, target in hmi.items():
        check(target in states, f"hmiAction {i} targets state {target}, which exists")
    comp_ids = []
    for s in states.values():
        for c in s.find("components"):
            comp_ids.append(int(c.get("id")))
            a = c.get("action")
            if c.tag in ("label", "image"):
                selectable = c.find("./properties/property[@id='2']")
                check(a is None and selectable is not None and selectable.get("value") == "false",
                      f"{c.tag} {c.get('id')}: no action and not selectable")
            else:
                check(a is not None and int(a) in actions, f"component {c.get('id')}: its action {a} exists")
            m = c.get("model")
            if c.tag in ("checkbox", "radiobutton"):
                check(m is not None and models.get(int(m)) == "raBoolModel", f"component {c.get('id')}: bool model {m}")
                check(int(a) in ra, f"component {c.get('id')}: a checkbox or radio button needs a raAction")
            if c.tag != "image":
                check(bool(c.get("text")), f"component {c.get('id')} has a text")
    check(len(comp_ids) == len(set(comp_ids)), "component ids are unique")

    # the plugin registers exactly the raActions
    want = {ids["SLP_ACT_" + name] for name in ("ON", "SPORT", "SCR_REV", "SCR_TYRE", "SCR_MINIMAL", "SHIFT_INDICATOR", "NIGHT")}
    want |= {ids["SLP_ACT_RPM0"] + k for k in range(ids["SLP_RPM_N"])}
    want |= {ids["SLP_ACT_REV_MAX0"] + k for k in range(ids["SLP_REV_MAX_N"])}
    check(ra == want, f"raActions in the XML {sorted(ra)} = handled by the plugin {sorted(want)}")
    for name in ("SLP_ACT_ON", "SLP_ACT_SPORT", "SLP_ACT_RPM0", "SLP_ACT_REV_MAX0", "SLP_ACT_SHIFT_INDICATOR", "SLP_ACT_NIGHT"):
        check(re.search(r"addAction\(self, " + name + r"\b", cpp) is not None, f"hudplus_plugin.cpp registers {name}")
    check(re.search(r"addAction\(self, SLP_ACT_MANUAL\b", cpp) is None and ids["SLP_ACT_MANUAL"] not in ra,
          "no manual-mode row (this car reports no gearbox mode)")
    for name in ("SLP_MODEL_ON", "SLP_MODEL_SPORT", "SLP_MODEL_SHIFT_INDICATOR", "SLP_MODEL_NIGHT"):
        check(models.get(ids[name]) == "raBoolModel", f"{name} {ids[name]} is a raBoolModel in the XML")
        check(re.search(r"updateModel\(" + name + r"\b", cpp) is not None, f"hudplus_plugin.cpp updates {name}")
    check(hmi.get(ids["SLP_ACT_POINT"]) == 200, "the Shift point row opens state 200")

    # The options appear in RPM order with the original IDs kept for 5,000–6,500 RPM.
    radios = [c for c in states[200].find("components") if c.tag == "radiobutton"]
    check(len(radios) == ids["SLP_RPM_N"], f"{len(radios)} radio buttons")
    original_offset = (ids["SLP_RPM_ORIG_FIRST"] - ids["SLP_RPM_FIRST"]) // ids["SLP_RPM_STEP"]
    check("SLP_ACT_RPM0 + rpmIdOffset(k)" in cpp and "SLP_MODEL_RPM0 + rpmIdOffset(j)" in cpp,
          "actions and model updates share the shift-point ID mapping")
    for k, c in enumerate(radios):
        rpm = ids["SLP_RPM_FIRST"] + k * ids["SLP_RPM_STEP"]
        offset = (k - original_offset) % ids["SLP_RPM_N"]
        check(int(c.get("action")) == ids["SLP_ACT_RPM0"] + offset and int(c.get("model")) == ids["SLP_MODEL_RPM0"] + offset,
              f"radio {k}: action and model")
        check(c.get("text") == f"{rpm:,} rpm", f"radio {k}: text {c.get('text')!r}, want {rpm:,} rpm")
    check(ids["SLP_RPM_FIRST"] <= ids["SLP_RPM_DEFAULT"] < ids["SLP_RPM_FIRST"] + ids["SLP_RPM_N"] * ids["SLP_RPM_STEP"]
          and (ids["SLP_RPM_DEFAULT"] - ids["SLP_RPM_FIRST"]) % ids["SLP_RPM_STEP"] == 0, "the default is a choice")

    rev_max_action = ids["SLP_ACT_REV_MAX"]
    rev_max_button = states[100].find(f"components/button[@action='{rev_max_action}']")
    rev_max = states[hmi[rev_max_action]]
    check(rev_max_button is not None and rev_max_button.get("text") == "Rev bar range"
          and rev_max.get("parentId") == "100", "the Rev bar range page opens from the main menu")
    maximums = list(range(4000, 8001, 1000))
    radios = rev_max.findall("components/radiobutton")
    check(len(radios) == ids["SLP_REV_MAX_N"] == len(maximums), "there are five maximum RPM choices")
    check(ids["SLP_REV_MAX_FIRST"] == maximums[0] and ids["SLP_REV_MAX_STEP"] == 1000
          and ids["SLP_REV_MAX_DEFAULT"] == maximums[-1], "maximum RPM ranges from 4,000 to 8,000, with 8,000 as the default")
    for k, (row, rpm) in enumerate(zip(radios, maximums)):
        check(row.get("text") == f"{rpm:,} rpm" and int(row.get("action")) == ids["SLP_ACT_REV_MAX0"] + k
              and int(row.get("model")) == ids["SLP_MODEL_REV_MAX0"] + k, f"maximum RPM {rpm}: label, action, and model")

    # the manifest
    man = ET.parse(manifest_path).getroot()
    check(man.findtext("name") == "HUDPlus" and man.findtext("file") == "{pluginDir}/HUDPlus", "manifest name/file")
    check(man.find("config").findtext("autoStart") == "yes", "autoStart")
    cid = int(man.find(".//pluginAppConnector").findtext("id"))
    on_car = {100, 102, 104, 107, 201, 217, 218}  # the car's Plugins, 2026-11-19
    check(cid not in on_car, f"connector id {cid} is not used on the car ({sorted(on_car)})")
    check(man.find(".//DescFile").text == "{pluginDir}/HUDPlus.xml", "DescFile")
    check(man.findtext(".//ImageDBFile") == "{pluginDir}/HUDPlus_ALL_Images.zip", "image database path")

    # the plugin's exported entry and its library name
    check('"HUD Plus"' in cpp and "pluginAppInfo" in cpp, "pluginAppInfo")
    print(f"{checks} checks, {fails} failed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:5]))
