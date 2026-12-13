# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Create and Print"
# description = "One tab from a file, a shared model or a photo to a Bambu Lab P1S: choose the print head, the resolution and the AMS colors."
# author = "Steven Jarosz"
# version = "0.2.2"
# ///
"""The Print tab: everything from a model to the Print window, for one Bambu Lab P1S.

Step 1 puts a model on the plate: a file, a shared model, or one made from a photo. A model that arrived
another way, such as from the Models tab, is picked up too. Step 2 asks for the print head, the resolution
and an AMS spool per color. Step 3 selects the app's own presets for those choices, slices, and Print opens
the app's Print window: nothing prints until the person presses its button.

From a photo: Claude Code (the `claude` command, with only its Read tool, in a folder that holds nothing but
this job) writes an OpenSCAD model with one part per filament, OpenSCAD renders it, and Claude compares the
picture with the photo once and corrects it.

Shared models: Thingiverse through its official API with the person's own key; the other sites have none, so
they open in the app's Models tab.

Claude and Thingiverse are contacted only when their button is pressed.
"""
import base64
import json
import os
import queue
import re
import shutil
import struct
import subprocess
import textwrap
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from xml.sax.saxutils import quoteattr

import orca

API = "https://api.thingiverse.com"
CDN = "https://cdn.thingiverse.com"
BED = 256
TOOLS = {
    "claude": ["~/.local/bin/claude", "/opt/homebrew/bin/claude", "/usr/local/bin/claude"],
    "openscad": ["/opt/homebrew/bin/openscad", "/usr/local/bin/openscad",
                 "/Applications/OpenSCAD.app/Contents/MacOS/OpenSCAD"],
}
MODEL_FILES = (".stl", ".3mf", ".step", ".stp", ".obj")
SLICED_FILES = (".gcode", ".gcode.3mf")
PRINTER, AGENT = "Bambu Lab P1S", "p1s-lan"
# The app's process preset for each print head and resolution. High Quality is Bambu's slow outer wall.
QUALITY = {
    "0.4": {"finest": "0.08mm High Quality @BBL X1C", "best": "0.12mm High Quality @BBL X1C", "faster": "0.20mm Standard @BBL X1C"},
    "0.2": {"finest": "0.06mm High Quality @BBL X1C 0.2 nozzle", "best": "0.08mm High Quality @BBL X1C 0.2 nozzle",
            "faster": "0.10mm Standard @BBL X1C 0.2 nozzle"},
}
PLATES = ("Textured PEI Plate", "High Temp Plate", "Cool Plate", "Engineering Plate", "Textured Cool Plate", "Supertack Plate")
# Particles in these clog a 0.2 mm nozzle.
COARSE = re.compile(r"\b(CF|GF|wood|marble|sparkle|glow)\b", re.I)
ANSWER = {"type": "object", "additionalProperties": False, "required": ["scad", "summary", "supports", "good"],
          "properties": {"scad": {"type": "string", "description": "The complete OpenSCAD file. Empty if good is true."},
                         "summary": {"type": "string", "description": "One plain sentence for the person on what was made, and any guess. Nothing about testing or rendering."},
                         "supports": {"type": "boolean", "description": "Whether it needs supports to print."},
                         "good": {"type": "boolean", "description": "Only when reviewing: true if nothing needs changing."}}}

KINDS = {
    "relief": "a flat color relief: a plaque, coaster, ornament or magnet. Flat back on z=0, a base 2 mm thick, features raised "
              "0.6 to 2.4 mm above it, printable without supports. Trace the subject's real outline and features from the photo "
              "with polygons and curves, not with a few circles; likeness matters most.",
    "figure": "a free-standing stylised figure of the subject. Build it from hulls, scaled spheres and rotated profiles so the "
              "silhouette and proportions are recognisable from every side. Give it a flat, stable bottom on z=0 and avoid "
              "overhangs beyond 50 degrees where you can.",
    "part": "a functional part. Follow every measurement in the description exactly, name the dimensions as variables at the top, "
            "use walls of at least 1.6 mm and 0.2 to 0.3 mm clearance for fits, and choose the orientation that prints strongest "
            "without supports. If a measurement that matters is missing, say in summary what you assumed.",
}


class Problem(Exception):
    """Something to tell the person in plain words."""


def find(tool):
    for path in TOOLS[tool]:
        path = os.path.expanduser(path)
        if os.path.exists(path):
            return path
    return None


def command(name, args=None):
    """Runs one of the app's commands and waits for its result."""
    reply = orca.host.tools.call(name, args or {})
    while isinstance(reply, dict) and reply.get("status") == "running" and reply.get("job"):
        reply = orca.host.tools.call("app_wait", {"for": "job", "job": reply["job"], "timeout_s": 50})
    return reply


def apart(a, b):
    """How different two #RRGGBB colors look, roughly: 0 to 765."""
    (r1, g1, b1), (r2, g2, b2) = ([int(c[i:i + 2], 16) for i in (1, 3, 5)] for c in (a, b))
    mean = (r1 + r2) / 2
    return ((2 + mean / 256) * (r1 - r2) ** 2 + 4 * (g1 - g2) ** 2 + (2 + (255 - mean) / 256) * (b1 - b2) ** 2) ** .5


# ---- The model ----------------------------------------------------------------------------------

def check_scad(text):
    """Generated code may only compute shapes: the statements that read other files are refused."""
    bare = re.sub(r'"(\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/', " ", text, flags=re.S)
    found = re.search(r"\b(import|include|use|surface)\b", bare)
    if found:
        raise Problem(f"The generated model tried to read another file ({found.group(1)}), so it was not run.")
    if not bare.strip():
        raise Problem("Claude returned no model. Try again, or describe it differently.")


def read_stl(path):
    """A binary or ASCII STL as ([vertices], [triangles])."""
    with open(path, "rb") as f:
        data = f.read()
    points = []
    if len(data) >= 84 and len(data) == 84 + 50 * struct.unpack_from("<I", data, 80)[0]:
        for at in range(84, len(data), 50):
            v = struct.unpack_from("<9f", data, at + 12)
            points += [v[0:3], v[3:6], v[6:9]]
    else:
        points = [tuple(map(float, m)) for m in re.findall(r"vertex\s+(\S+)\s+(\S+)\s+(\S+)", data.decode("ascii", "replace"))]
    index, triangles = {}, []
    for i in range(0, len(points) - 2, 3):
        t = tuple(index.setdefault(p, len(index)) for p in points[i:i + 3])
        if len(set(t)) == 3:
            triangles.append(t)
    return list(index), triangles


def bounds(meshes):
    every = [v for vertices, _ in meshes for v in vertices]
    return [min(v[i] for v in every) for i in range(3)], [max(v[i] for v in every) for i in range(3)]


def write_3mf(path, title, parts):
    """One object with a part per filament: parts is [(filament number, mesh)]. It holds no printer settings,
    so importing it leaves the project's printer, filaments and process alone."""
    low, high = bounds([mesh for _, mesh in parts])
    center = [(low[0] + high[0]) / 2, (low[1] + high[1]) / 2, low[2]]
    ns = ('xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02" '
          'xmlns:BambuStudio="http://schemas.bambulab.com/package/2021"')
    model = [f'<?xml version="1.0" encoding="UTF-8"?>\n<model unit="millimeter" xml:lang="en-US" {ns}>',
             ' <metadata name="Application">BambuStudio-2.3.1</metadata>\n <metadata name="BambuStudio:3mfVersion">1</metadata>',
             " <resources>"]
    for n, (_, (vertices, triangles)) in enumerate(parts, 1):
        model.append(f'  <object id="{n}" type="model"><mesh><vertices>')
        model += [f'<vertex x="{x - center[0]:.5f}" y="{y - center[1]:.5f}" z="{z - center[2]:.5f}"/>' for x, y, z in vertices]
        model.append("</vertices><triangles>")
        model += [f'<triangle v1="{a}" v2="{b}" v3="{c}"/>' for a, b, c in triangles]
        model.append("</triangles></mesh></object>")
    whole = len(parts) + 1
    model.append(f'  <object id="{whole}" type="model"><components>')
    model += [f'<component objectid="{n}"/>' for n in range(1, whole)]
    model.append(f'</components></object>\n </resources>\n <build><item objectid="{whole}" '
                 f'transform="1 0 0 0 1 0 0 0 1 {BED / 2} {BED / 2} 0" printable="1"/></build>\n</model>')
    settings = [f'<?xml version="1.0" encoding="UTF-8"?>\n<config><object id="{whole}"><metadata key="name" value={quoteattr(title)}/>',
                f'<metadata key="extruder" value="{parts[0][0]}"/>']
    settings += [f'<part id="{n}" subtype="normal_part"><metadata key="name" value="Filament {slot}"/>'
                 f'<metadata key="extruder" value="{slot}"/></part>' for n, (slot, _) in enumerate(parts, 1)]
    settings.append("</object></config>")
    types = ('<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
             '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
             '<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
    rels = ('<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Target="/3D/3dmodel.model" Id="rel-1" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>'
            "</Relationships>")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", types)
        z.writestr("_rels/.rels", rels)
        z.writestr("3D/3dmodel.model", "\n".join(model))
        z.writestr("Metadata/model_settings.config", "\n".join(settings))


# ---- Thingiverse --------------------------------------------------------------------------------

class SameHostKey(urllib.request.HTTPRedirectHandler):
    """The key goes to the API only, not to wherever it sends a download."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new is not None and urllib.parse.urlsplit(newurl).netloc != urllib.parse.urlsplit(API).netloc:
            new.remove_header("Authorization")
        return new


def fetch(url, key=None, limit=200 << 20):
    if urllib.parse.urlsplit(url).scheme != "https":
        raise Problem("Thingiverse gave an address that isn't secure, so it was not opened.")
    request = urllib.request.Request(url, headers={"User-Agent": "OrcaSlicer-plugin"})
    if key:
        request.add_header("Authorization", "Bearer " + key)
    try:
        with urllib.request.build_opener(SameHostKey).open(request, timeout=30) as reply:
            data = reply.read(limit + 1)
    except urllib.error.HTTPError as e:
        raise Problem("Thingiverse refused the key. Check it and save it again." if e.code in (401, 403)
                      else f"Thingiverse answered with error {e.code}.") from None
    except OSError as e:
        raise Problem(f"Could not reach Thingiverse ({e}).") from None
    if len(data) > limit:
        raise Problem("That file is too large to open here.")
    return data


# ---- The tab ------------------------------------------------------------------------------------

class PrintPage(orca.pages.PagesPluginCapabilityBase):
    def __init__(self):
        super().__init__()
        self.jobs, self.worker, self.running, self.stopped = queue.Queue(), None, None, False
        self.model = None   # the latest photo model: folder, request, filaments, file, kind, title
        self.tab = None     # this page's tab, to come back to from the one a command opens

    def get_name(self):
        return "Print"

    def get_icon(self):
        return "tab_3d_active"

    def get_ui(self):
        return PAGE

    # The page's messages arrive on the UI thread; the app's commands need another one.
    def on_message(self, data):
        if isinstance(data, str):
            data = json.loads(data)
        do = data.get("do")
        if do == "cancel":
            self.stopped = True
            if self.running:
                self.running.kill()
            return
        if do not in ("start", "refresh", "link", "connect", "open", "create", "revise", "plate", "ready", "layers", "print", "plates", "key", "find", "take", "site"):
            return
        self.jobs.put((do, data))
        if self.worker is None or not self.worker.is_alive():
            self.worker = threading.Thread(target=self.work, daemon=True)
            self.worker.start()

    def on_cancelled(self):
        self.stopped = True
        if self.running:
            self.running.kill()
        self.jobs.put((None, None))

    on_unload = on_cancelled

    def work(self):
        while True:
            do, data = self.jobs.get()
            if do is None:
                return
            self.stopped = False
            if do not in ("refresh", "link"):
                self.post_message({"busy": do})
            try:
                getattr(self, "do_" + do)(data)
            except Problem as e:
                self.post_message({"problem": str(e)})
            except orca.host.tools.ToolError as e:
                self.post_message({"problem": str(e)})
            except PermissionError as e:
                self.post_message({"problem": f"OrcaSlicer did not allow this: {e}. If it asked for permission, answer it and try again."})
            except Exception as e:
                self.post_message({"problem": f"Something went wrong: {type(e).__name__}: {e}"})
            if do not in ("refresh", "link"):
                self.post_message({"busy": None})

    def say(self, text):
        self.post_message({"progress": text})

    def settings(self):
        try:
            return json.loads(self.get_config()) or {}
        except (TypeError, ValueError):
            return {}

    def run(self, args, cwd, stdin="", timeout=600):
        # Files in the job's folder, which need no grant: Python opens a pipe in a way that asks for one.
        names = [os.path.join(cwd, name) for name in ("in.txt", "out.txt", "err.txt")]
        with open(names[0], "w", encoding="utf-8") as f:
            f.write(stdin)
        with open(names[0], "rb") as given, open(names[1], "wb") as out_file, open(names[2], "wb") as err_file:
            self.running = subprocess.Popen(args, cwd=cwd, stdin=given, stdout=out_file, stderr=err_file)
            try:
                code = self.running.wait(timeout)
            except subprocess.TimeoutExpired:
                self.running.kill()
                self.running.wait()
                raise Problem(f"{os.path.basename(args[0])} took longer than {timeout // 60} minutes and was stopped.") from None
            finally:
                self.running = None
        texts = []
        for name in names[1:]:
            with open(name, encoding="utf-8", errors="replace") as f:
                texts.append(f.read())
        out, err = texts
        if self.stopped:
            raise Problem("Stopped.")
        return code, out, err

    # -- setup

    def do_start(self, _):
        chosen = self.settings()
        self.post_message({"key": bool(chosen.get("thingiverse_key")), "missing": [name for name in TOOLS if not find(name)],
                           "chosen": {k: chosen.get(k) for k in ("head", "quality", "bed")}})
        self.do_refresh(None)

    def printer(self):
        """Whether the printer is connected, its fitted nozzle ("0.4", or None) and its spools."""
        status = command("printer_status")
        if not status.get("connected") or not status.get("online"):
            return False, None, []
        fitted = next((f"{d:.1f}" for d in status.get("nozzle_diameters", []) if d > 0), None)
        spools = []
        for s in status.get("ams", []):
            unit, slot = int(s["ams"]), int(s["slot"])
            spools.append({"n": unit * 4 + slot + 1, "name": (chr(65 + unit) if unit < 26 else "HT") + str(slot + 1), "loaded": s["loaded"],
                           "type": s["type"], "color": s["colour"], "id": s["filament_id"]})
        return True, fitted, spools

    def on_plate(self):
        """What the current plate holds, and the filament slots it prints with."""
        plates = command("plate_list")["items"]
        now = next((p for p in plates if p["current"]), plates[0])
        listed = next((p for p in command("object_list", {"detail": True})["plates"] if p["index"] == now["index"]), {"objects": []})
        colors = {f["filament_slot"]: f["colour"][:7] for f in command("filament_list")["filaments"] if not f.get("mixed")}
        used, names, size = set(), [], None
        for o in listed["objects"]:
            names.append(o["name"])
            size = o["bbox"]["size"]
            for part in o["parts"]:
                if part.get("type", "part") == "part":
                    used.add(part.get("filament") or o["filament"])
                    used |= {int(n) for n in (part.get("painted") or {}).get("mmu", {})}
        return {"names": names, "size": size if len(names) == 1 else None, "plate": now["index"], "plates": len(plates),
                "sliced": now["sliced"] and not names,   # a file that came sliced: it has toolpaths and no models
                "slots": [{"n": n, "color": colors.get(n, "#CCCCCC")} for n in sorted(used)]}

    def do_refresh(self, _):
        tab = command("app_state")["tab"]
        if tab.startswith("plugin."):
            self.tab = tab
        link, fitted, spools = self.printer()
        self.post_message({"now": {"link": link, "fitted": fitted, "spools": spools, **self.on_plate()}})

    def do_link(self, _):
        """The page asks every few seconds, so its light follows a printer that drops or comes back."""
        try:
            link = self.printer()[0]
        except (Problem, orca.host.tools.ToolError):
            return  # the app is busy, with a dialog for one: the page stops trusting an old answer by itself
        self.post_message({"link": link})

    def back(self):
        if self.tab:
            command("view_set", {"tab": self.tab})

    # -- from a photo

    def ask_claude(self, prompt, folder):
        claude = find("claude")
        if not claude:
            raise Problem("Claude Code was not found on this Mac.")
        code, out, err = self.run([claude, "-p", "--tools", "Read", "--allowedTools", "Read", "--strict-mcp-config",
                                   "--setting-sources", "", "--no-session-persistence", "--output-format", "json",
                                   "--json-schema", json.dumps(ANSWER)], folder, prompt)
        try:
            reply = json.loads(out)
        except ValueError:
            raise Problem(f"Claude did not answer: {(err or out).strip()[:300]}") from None
        answer = reply.get("structured_output")
        if code or reply.get("is_error") or not isinstance(answer, dict):
            raise Problem(f"Claude did not finish: {str(reply.get('result') or reply.get('subtype'))[:300]}")
        return answer

    def render(self, scad, folder, filaments):
        """The meshes and pictures of a model. Raises ValueError with OpenSCAD's words when it doesn't build."""
        check_scad(scad)
        openscad = find("openscad")
        if not openscad:
            raise Problem("OpenSCAD was not found on this Mac.")
        with open(os.path.join(folder, "model.scad"), "w", encoding="utf-8") as f:
            f.write(scad)
        parts = []
        for f in filaments:
            stl = os.path.join(folder, f"f{f['n']}.stl")
            if os.path.exists(stl):
                os.remove(stl)
            code, _, err = self.run([openscad, "-D", f'part="f{f["n"]}"', "-o", stl, "model.scad"], folder, timeout=300)
            if code and "top level object is empty" not in err:
                raise ValueError(err[-1500:])
            if not code:
                mesh = read_stl(stl)
                if mesh[1]:
                    parts.append((f["n"], mesh))
        if not parts:
            raise ValueError("No part produced any geometry. Each filament's geometry must render when part is its name.")
        low, high = bounds([mesh for _, mesh in parts])
        size = [high[i] - low[i] for i in range(3)]
        if max(size) > BED:
            raise ValueError(f"The model is {size[0]:.0f} x {size[1]:.0f} x {size[2]:.0f} mm, larger than the printer's {BED} mm.")
        # One picture file that calls each part in its filament's color.
        with open(os.path.join(folder, "preview.scad"), "w", encoding="utf-8") as f:
            f.write("".join(f'color("{c["color"]}") import("f{c["n"]}.stl");\n' for c in filaments if any(c["n"] == n for n, _ in parts)))
        x, y, z = ((low[i] + high[i]) / 2 for i in range(3))
        for name, turn in (("top", "0,0,0"), ("tilt", "55,0,25")):
            code, _, err = self.run([openscad, f"--camera={x},{y},{z},{turn},500", "--viewall", "--projection=o", "--imgsize=900,900",
                                     "-o", f"{name}.png", "preview.scad"], folder, timeout=300)
            if code:
                raise Problem(f"The preview could not be drawn: {err[-300:]}")
        return parts, size

    def build(self, prompt, folder, filaments, review):
        """Asks for a model, lets Claude repair what doesn't build, and has it compare the result with the request once."""
        self.say("Claude is designing the model. This usually takes one to three minutes…")
        answer = self.ask_claude(prompt, folder)
        for attempt in range(3):
            self.say("Building the model…")
            try:
                parts, size = self.render(answer["scad"], folder, filaments)
                break
            except ValueError as e:
                if attempt == 2:
                    raise Problem(f"The model still doesn't build after two corrections. OpenSCAD said: {str(e)[-300:]}") from None
                self.say("Claude is correcting the model…")
                answer = self.ask_claude(f"{prompt}\n\nYour file model.scad is in the current folder and failed:\n{e}\nReturn the corrected file.",
                                         folder)
        if review:
            self.say("Claude is checking the result…")
            better = self.ask_claude(
                f"{prompt}\n\nThis was done: model.scad is in the current folder, and top.png and tilt.png show it. Read them"
                " and compare them with the request. If something important is wrong, return the whole corrected file with good false."
                " Otherwise return good true and an empty scad.", folder)
            if not better["good"] and better["scad"].strip():
                old = answer, parts, size
                try:
                    self.say("Building the improved model…")
                    parts, size = self.render(better["scad"], folder, filaments)
                    answer = better
                except (ValueError, Problem):
                    if self.stopped:
                        raise Problem("Stopped.") from None
                    answer, parts, size = old
                    self.render(answer["scad"], folder, filaments)   # puts the earlier model's files back
        return answer, parts, size

    def do_create(self, data):
        filaments = [{"n": int(f["n"]), "type": str(f["type"])[:20], "color": f["color"]} for f in data.get("filaments", [])
                     if re.fullmatch(r"#[0-9A-Fa-f]{6}", str(f.get("color")))]
        words, kind, size = str(data.get("words", "")).strip()[:4000], data.get("kind"), float(data.get("size") or 80)
        if not filaments:
            raise Problem("Choose at least one filament.")
        if not words and not data.get("photo"):
            raise Problem("Add a photo, a description, or both.")
        if kind not in KINDS or not 10 <= size <= BED:
            raise Problem(f"Choose what to make, and a size from 10 to {BED} mm.")
        root = os.path.join(orca.host.plugin.storage(), "models")
        folder = os.path.join(root, time.strftime("%Y%m%d-%H%M%S"))
        os.makedirs(folder, exist_ok=True)
        photo = ""
        if data.get("photo"):
            with open(os.path.join(folder, "photo.jpg"), "wb") as f:
                f.write(base64.b64decode(data["photo"].split(",", 1)[1]))
            photo = "Read photo.jpg in the current folder first. "
        slots = "\n".join(f'- "f{f["n"]}": {f["type"]}, {f["color"]}' for f in filaments)
        measured = "unless the description gives measurements, " if kind == "part" else ""
        head = data.get("head") if data.get("head") in QUALITY else "0.4"
        prompt = (f"{photo}Design a model for a 3D printer with a {head} mm nozzle: {KINDS[kind]}\n\n"
                  f"What the person asked for:\n<description>\n{words or 'A good likeness of the subject of the photo.'}\n</description>\n\n"
                  f"Size: {measured}the longest side is {size:g} mm.\nThe filaments, each a part of the same model:\n{slots}\n\n"
                  "Write one OpenSCAD file:\n"
                  f'- It starts with part = "f{filaments[0]["n"]}"; and renders only that filament\'s geometry for each of the names above.\n'
                  "- Use the filaments whose colors suit the subject; leave one out if it has no use. Parts touch and don't overlap.\n"
                  f"- No detail narrower than {2 * float(head):g} mm. Everything is one connected solid resting on z=0.\n"
                  "- Only OpenSCAD's own shapes and functions: no import, include, use, surface or text in unusual fonts.\n"
                  "- It must render within a minute.")
        answer, parts, size = self.build(prompt, folder, filaments, review=True)
        self.keep(folder, prompt, filaments, answer, parts, size, kind, words)

    def do_revise(self, data):
        m, words = self.model, str(data.get("words", "")).strip()[:4000]
        if not m:
            raise Problem("Create a model first.")
        if not words:
            raise Problem("Say what to change.")
        prompt = (f"{m['prompt']}\n\nThis was done: model.scad is in the current folder, and top.png and tilt.png show it. Read them. "
                  f"The person now asks for this change:\n<change>\n{words}\n</change>\nReturn the whole changed file, with good false.")
        answer, parts, size = self.build(prompt, m["folder"], m["filaments"], review=False)
        self.keep(m["folder"], m["prompt"], m["filaments"], answer, parts, size, m["kind"], m["title"])

    def keep(self, folder, prompt, filaments, answer, parts, size, kind, title):
        title = textwrap.shorten(title, 48, placeholder="…") or "Photo model"
        path = os.path.join(folder, "model.3mf")
        write_3mf(path, title, [(slot, mesh) for slot, (_, mesh) in enumerate(parts, 1)])   # its own slots, from 1
        self.model = {"folder": folder, "prompt": prompt, "filaments": filaments, "path": path, "kind": kind, "title": title,
                      "colors": [next(f["color"] for f in filaments if f["n"] == n) for n, _ in parts]}
        pictures = []
        for name in ("top.png", "tilt.png"):
            with open(os.path.join(folder, name), "rb") as f:
                pictures.append("data:image/png;base64," + base64.b64encode(f.read()).decode())
        self.post_message({"model": {"summary": answer["summary"], "pictures": pictures, "supports": answer["supports"],
                                     "size": " × ".join(f"{s:.1f}" for s in size) + " mm", "colors": self.model["colors"]}})

    # -- onto the plate

    def settle(self, reply):
        """Waits while the app asks the person something about a file."""
        if isinstance(reply, dict) and (reply.get("status") == "blocked_by_dialog" or reply.get("dialogs")):
            self.say("OrcaSlicer has a question about this file. Answer it to go on…")
            while dialogs := command("app_state")["dialogs"]:
                if self.stopped:
                    raise Problem("Stopped.")
                # The file's own printer settings against the app's. The person's were dropped with their consent in load().
                if "UnsavedChangesDialog" in dialogs[-1]["class"]:
                    command("dialog_answer", {"button": "Discard"})
                # Whether to switch to the connected printer, which load() does itself.
                elif "TipsDialog" in dialogs[-1]["class"]:
                    command("dialog_answer", {"button": "No"})
                time.sleep(1)
            if reply.get("job"):
                return command("app_wait", {"for": "job", "job": reply["job"], "timeout_s": 50})
        return reply

    def load(self, path, project=True):
        """Puts a model file on an empty plate, in place of what is there. A 3MF opens as a project, which keeps
        its colors and plates; one that holds shapes only takes project=False."""
        if any(p["objects"] for p in command("object_list")["plates"]):
            if orca.host.ui.message("Replace what is on the plate with the new model?\n\nChanges to the current project that you haven't saved are lost.",
                                    "Print", "yes_no", "question") != "yes":
                raise Problem("Nothing was changed.")
        self.say("Placing it on the plate…")
        linked = self.printer()[0]
        command("project_new", {"discard_changes": True, "preset_changes": "discard"})
        if project and path.lower().endswith((".3mf", ".gcode")):
            self.settle(command("project_open", {"path": path, "discard_changes": True, "silent": True}))
        else:
            self.settle(command("project_import", {"paths": [path]}))
        # A project brings the printer preset it was saved with, and the app drops the printer for one without the plugin.
        if linked and self.agent() != AGENT:
            self.do_connect({})
        self.do_refresh(None)
        self.back()
        now = self.on_plate()
        if not now["names"] and not now["sliced"]:
            raise Problem("OrcaSlicer found nothing to print in that file.")

    def do_open(self, _):
        path = orca.host.ui.open_file("Choose a model or a sliced file", [e.lstrip(".") for e in MODEL_FILES] + ["gcode"])
        if path:
            self.load(path)

    def do_plate(self, _):
        if not self.model:
            raise Problem("Create a model first.")
        self.load(self.model["path"], project=False)
        for slot, color in enumerate(self.model["colors"], 1):
            command("filament_set_colour", {"filament_slot": slot, "colour": color})
        self.do_refresh(None)

    def do_plates(self, data):
        command("plate_select", {"plate": int(data["plate"])})
        self.do_refresh(None)
        self.back()

    # -- ready to print

    def do_connect(self, data):
        """The app connects when a printer preset that uses the P1S LAN plugin is selected, so this selects it. One that
        is selected already lost its printer, and has to be left first. The presets' unsaved changes are kept."""
        listed = command("preset_list", {"type": "printer", "limit": 500})["items"]
        current = next((p for p in listed if p.get("selected")), {})
        ours = current.get("printer_model") == PRINTER and current.get("nozzle") in QUALITY
        head = current["nozzle"] if ours else data.get("head") if data.get("head") in QUALITY else "0.4"
        self.say("Connecting to the printer…")
        if ours and self.agent() == AGENT:
            command("preset_select", {"type": "printer", "name": f"{PRINTER} {head} nozzle", "preset_changes": "transfer"})
        self.select_printer(head, "transfer")
        for _ in range(25):
            if self.stopped:
                raise Problem("Stopped.")
            try:
                if self.printer()[0]:
                    break
            except orca.host.tools.ToolError:
                pass  # the app's own message that it could not connect is open
            time.sleep(1)
        else:
            self.post_message({"link": False})
            raise Problem("The printer did not answer. Check that it is on and on your network, then press Connect again.")
        self.do_refresh(None)

    def agent(self):
        return command("settings_get", {"type": "printer", "keys": ["printer_agent"]})["items"][0]["value"]

    def select_printer(self, head, changes="discard"):
        """Selects the P1S preset with this nozzle that prints over the LAN, and makes one if there is none."""
        mine = [p for p in command("preset_list", {"type": "printer", "source": "user"})["items"]
                if p.get("printer_model") == PRINTER and p.get("nozzle") == head]
        for p in sorted(mine, key=lambda p: (not p.get("selected"), "LAN" not in p["name"])):
            command("preset_select", {"type": "printer", "name": p["name"], "preset_changes": changes})
            if self.agent() == AGENT:
                return
        name = f"{PRINTER} {head} nozzle - LAN PRINT"
        if any(p["name"] == name for p in mine):
            raise Problem(f"The printer preset “{name}” no longer uses P1S LAN as its Printer Agent. Set that in Prepare, or delete the preset.")
        path = os.path.join(orca.host.plugin.storage(), "printer.json")
        with open(path, "w", encoding="utf-8") as f:
            json.dump({"from": "User", "inherits": f"{PRINTER} {head} nozzle", "name": name, "printer_settings_id": name,
                       "printer_agent": AGENT, "version": "2.5.3.0"}, f)
        command("preset_import", {"path": path, "on_conflict": "skip"})
        command("preset_select", {"type": "printer", "name": name, "preset_changes": changes})

    def spool_preset(self, spool, head):
        """The app's preset for a spool on the selected printer: its own, else the Generic one of its material."""
        fits = command("preset_list", {"type": "filament", "filament_type": spool["type"], "include_uninstalled": True, "limit": 500})["items"]
        own = [p for p in fits if spool["id"] and p.get("filament_id") == spool["id"]]
        generic = [p for p in fits if (p.get("alias") or p["name"]).split(" @")[0] == "Generic " + spool["type"]]
        found = sorted(own, key=lambda p: (not p["user"], not p.get("installed", True))) or sorted(generic, key=lambda p: not p.get("installed", True))
        if not found:
            raise Problem(f"OrcaSlicer has no {spool['type']} settings for the {head} mm print head (spool {spool['name']}).")
        if head == "0.2" and COARSE.search(found[0]["name"] + " " + spool["type"]):
            raise Problem(f"Spool {spool['name']} ({found[0]['name'].split(' @')[0]}) can clog the 0.2 mm print head. Choose another spool, or the 0.4 mm head.")
        if not found[0].get("installed", True):
            command("filament_install", {"names": [found[0]["name"]]})
        return found[0]["name"]

    def do_ready(self, data):
        head, quality, bed = str(data.get("head")), data.get("quality"), data.get("bed")
        if head not in QUALITY or quality not in QUALITY[head] or bed not in PLATES:
            raise Problem("Choose a print head, a resolution and a build plate.")
        now = self.on_plate()
        if not now["names"]:
            raise Problem("There is no model on the plate.")
        link, _, spools = self.printer()
        if not link:
            raise Problem("The printer isn't connected, so its spools can't be read. Press Connect, then try again.")
        if not spools:
            raise Problem("The printer reports no AMS spools. Check the AMS in the Device tab, then try again.")
        chosen = {}
        for slot in now["slots"]:
            spool = next((s for s in spools if s["n"] == (data.get("spools") or {}).get(str(slot["n"]))), None)
            if not spool or not spool["loaded"]:
                raise Problem("Choose a loaded spool for every color.")
            if not spool["type"]:
                raise Problem(f"Spool {spool['name']} has no material set. Set it in the Device tab or on the printer, then try again.")
            chosen[slot["n"]] = spool
        kinds = {s["type"].split("-")[0] for s in chosen.values()}   # PLA-CF prints with PLA
        if len(kinds) > 1:
            raise Problem(f"These spools don't print together: {' and '.join(sorted(kinds))} don't bond well and need different temperatures. Choose spools of one material.")
        self.save_config(json.dumps({**self.settings(), "head": head, "quality": quality, "bed": bed}))

        self.say("Choosing the best settings…")
        self.select_printer(head)
        command("preset_select", {"type": "process", "name": QUALITY[head][quality], "preset_changes": "discard"})
        presets = {s["n"]: self.spool_preset(s, head) for s in chosen.values()}
        # After the printer, whose change puts other presets in the slots.
        for n, spool in chosen.items():
            command("preset_select", {"type": "filament", "filament_slot": n, "name": presets[spool["n"]], "preset_changes": "discard"})
            command("filament_set_colour", {"filament_slot": n, "colour": spool["color"]})
        if data.get("supports") != "none":
            command("settings_set", {"type": "process", "values": {"enable_support": "1", "support_type": "tree(auto)"}})
        command("plate_set_settings", {"plate": now["plate"], "values": {"curr_bed_type": bed}})

        self.say("Slicing…")
        reply = command("plate_slice", {"plates": now["plate"]})
        plate = (reply.get("plates") or [{}])[0]
        if plate.get("outcome") != "ok":
            why = plate.get("error") or plate.get("message") or plate.get("errors") or reply.get("message") or plate or reply
            raise Problem(f"It could not be sliced: {why if isinstance(why, str) else json.dumps(why)[:300]}")
        picture = ""
        try:
            path = os.path.join(orca.host.plugin.storage(), "sliced.gcode.3mf")
            command("project_export", {"format": "sliced_3mf", "path": path, "overwrite": True, "plates": now["plate"]})
            with zipfile.ZipFile(path) as z:
                picture = "data:image/png;base64," + base64.b64encode(z.read(f"Metadata/plate_{now['plate'] + 1}.png")).decode()
        except (orca.host.tools.ToolError, OSError, KeyError, zipfile.BadZipFile):
            pass   # the print needs no picture
        support = sum(f.get("support_g", 0) for f in plate["filaments"])
        self.do_refresh(None)
        self.back()
        self.post_message({"sliced": {"time": plate["time"], "grams": plate["filament_g"], "picture": picture, "layers": plate["layers"],
                                      "settings": QUALITY[head][quality].split(" @")[0] + f", {head} mm head", "support": support > 0,
                                      "spools": [f"{s['name']} {presets[s['n']].split(' @')[0]}" for s in {s["n"]: s for s in chosen.values()}.values()]}})

    def do_layers(self, _):
        command("view_set", {"tab": "preview"})

    def do_print(self, _):
        command("print_start")

    # -- shared models

    def do_key(self, data):
        key = str(data.get("key", "")).strip()
        if key and not re.fullmatch(r"[A-Za-z0-9_-]{8,200}", key):
            raise Problem("That doesn't look like a Thingiverse key.")
        self.save_config(json.dumps({**self.settings(), "thingiverse_key": key}))
        self.post_message({"key": bool(key)})

    def do_site(self, data):
        command("app_search_models", {"site": str(data.get("site")), "words": str(data.get("words", ""))[:200]})

    def do_find(self, data):
        key, words = self.settings().get("thingiverse_key"), str(data.get("words", "")).strip()[:200]
        if not key or not words:
            raise Problem("Type what to look for." if key else "Save a Thingiverse key first.")
        self.say("Searching Thingiverse…")
        found = json.loads(fetch(f"{API}/search/{urllib.parse.quote(words, safe='')}?type=things&per_page=12&sort=relevant", key))
        hits = found.get("hits", []) if isinstance(found, dict) else found
        things = []
        for hit in hits[:12]:
            picture = hit.get("preview_image") or hit.get("thumbnail") or ""
            try:
                # Only Thingiverse's picture server, and without the key.
                picture = ("data:image/jpeg;base64," + base64.b64encode(fetch(picture, limit=2 << 20)).decode()
                           if picture.startswith(CDN + "/") else "")
            except Problem:
                picture = ""
            things.append({"id": int(hit["id"]), "name": str(hit.get("name", ""))[:100], "picture": picture,
                           "by": str((hit.get("creator") or {}).get("name", ""))[:60], "likes": hit.get("like_count")})
        self.post_message({"found": things})

    def do_take(self, data):
        key, thing = self.settings().get("thingiverse_key"), int(data["id"])
        self.say("Getting the model's files…")
        about = json.loads(fetch(f"{API}/things/{thing}", key))
        files = [f for f in json.loads(fetch(f"{API}/things/{thing}/files", key)) if str(f.get("name", "")).lower().endswith(MODEL_FILES)]
        if not files:
            raise Problem("This model has no file that can be printed.")
        if "file" not in data:
            self.post_message({"files": {"id": thing, "name": str(about.get("name", ""))[:100], "license": str(about.get("license") or "not stated")[:100],
                                         "files": [{"id": f["id"], "name": f["name"], "mb": round((f.get("size") or 0) / 1e6, 1)} for f in files]}})
            return
        chosen = next((f for f in files if f["id"] == data["file"]), None)
        if not chosen:
            raise Problem("That file is no longer there.")
        url = chosen.get("download_url") or f"{API}/files/{int(chosen['id'])}/download"
        if not url.startswith(API + "/"):
            raise Problem("Thingiverse gave an unexpected address for this file, so it was not opened.")
        folder = os.path.join(orca.host.plugin.storage(), "thingiverse", str(thing))
        os.makedirs(folder, exist_ok=True)
        name = re.sub(r"[^A-Za-z0-9._ -]", "_", os.path.basename(chosen["name"])).lstrip(".")[-100:]
        path = os.path.join(folder, name)
        with open(path, "wb") as f:
            f.write(fetch(url, key))
        self.load(path)


@orca.plugin
class CreateAndPrint(orca.base):
    def register_capabilities(self):
        programs = [path for path in map(find, TOOLS) if path]
        orca.request_permissions(process=programs, network=[API, CDN], threading=True, tools=True)
        orca.register_capability(PrintPage)


PAGE = r"""<!doctype html><html lang="en"><head><meta charset="utf-8"><style>
*{box-sizing:border-box}
body{margin:0;font:14px/1.45 -apple-system,system-ui,sans-serif;background:var(--orca-bg,#fff);color:var(--orca-fg,#222)}
#bar{position:sticky;top:0;z-index:2;background:var(--orca-bg,#fff);border-bottom:1px solid var(--orca-border,#8885);padding:10px 24px;display:flex;gap:12px;align-items:center;min-height:54px}
h1{font-size:20px;margin:0}h2{font-size:16px;margin:0 0 12px}
#status{flex:1}#status.bad{color:#d9480f;font-weight:600}#link{flex:none;padding:6px 14px;border-radius:99px;font-weight:700;color:#fff;background:#666}
#link::before{content:"";display:inline-block;width:10px;height:10px;border-radius:50%;background:#fff;margin-right:8px}
#link.on{background:#15803d}#link.off{background:#c81e1e}#link.off::before{background:none;box-shadow:inset 0 0 0 2px #fff}
main{max-width:1180px;margin:0 auto;padding:20px 24px;display:grid;gap:18px;grid-template-columns:minmax(0,1fr) minmax(0,1fr);align-items:start}
section{border:1px solid var(--orca-border,#8885);border-radius:10px;padding:16px}.side{display:grid;gap:18px}
label,.label{display:block;margin:14px 0 6px;font-weight:600}
textarea,input,select{width:100%;font:inherit;color:inherit;background:transparent;border:1px solid var(--orca-border,#8888);border-radius:6px;padding:8px}
select option{color:#222}textarea{min-height:80px;resize:vertical}
button{font:inherit;padding:8px 14px;border-radius:6px;border:1px solid var(--orca-border,#8888);background:transparent;color:inherit;cursor:pointer}
button.main{background:#00796b;border-color:#00796b;color:#fff;font-weight:600}button.big{width:100%;padding:13px;font-size:16px}
button:disabled{opacity:.45;cursor:default}:focus-visible{outline:2px solid #009688;outline-offset:1px}
.row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}.row>input{flex:1;min-width:150px;width:auto}
.pick{display:grid;grid-auto-flow:column;grid-auto-columns:1fr;gap:8px}.pick button{padding:10px 8px;text-align:center}
.pick b{display:block}.pick span{font-size:12.5px;opacity:.8}.pick button[aria-pressed=true]{border:2px solid #009688;padding:9px 7px;background:#00968822}
.small{font-size:12.5px;opacity:.8}.note{border-left:3px solid #d9480f;padding:6px 10px;margin:12px 0 0;background:#d9480f18}
#drop{border:2px dashed var(--orca-border,#8888);border-radius:8px;min-height:120px;display:grid;place-items:center;cursor:pointer;text-align:center;padding:8px}
#drop img{max-width:100%;max-height:200px;border-radius:4px}
.dot{width:22px;height:22px;border-radius:50%;border:1px solid #8888;flex:none;display:inline-block}
.color{display:grid;grid-template-columns:auto auto 1fr;gap:10px;align-items:center;margin-bottom:8px}.spools{display:flex;gap:6px;flex-wrap:wrap}
.spool{display:flex;gap:6px;align-items:center;padding:5px 10px}.spool[aria-pressed=true]{border:2px solid #009688;padding:4px 9px;background:#00968822}
.pictures{display:grid;grid-template-columns:1fr 1fr;gap:8px}.pictures img,#picture{width:100%;border-radius:6px}#picture{max-height:300px;object-fit:contain;background:#8882}
#cost{font-size:17px;font-weight:600;margin:10px 0 4px}
#things{display:grid;grid-template-columns:repeat(auto-fill,minmax(140px,1fr));gap:10px;margin-top:12px}
.thing{text-align:left;padding:8px}.thing img{width:100%;aspect-ratio:4/3;object-fit:cover;border-radius:4px;background:#8883}
summary{cursor:pointer;margin-top:14px}[hidden]{display:none!important}@media(max-width:860px){main{grid-template-columns:1fr}}
</style></head><body>
<div id="bar"><h1>Print</h1><div id="status" role="status"></div><span id="link" role="status">Checking printer…</span><button id="connect" hidden>Connect</button><button id="stop" hidden>Stop</button></div>
<main>
<section><h2>1. Choose what to print</h2>
 <div class="pick" id="from"><button data-v="file"><b>File</b><span>from this Mac</span></button><button data-v="find"><b>Shared model</b><span>search the web</span></button><button data-v="photo"><b>Photo</b><span>make it with Claude</span></button></div>
 <div id="file"><p>Open a model (STL, 3MF, STEP or OBJ), or a file that is already sliced.</p><button id="open" class="main">Choose a file…</button></div>
 <div id="find"><label for="words2">What are you looking for?</label><input id="words2" placeholder="For example: cable clip">
  <p class="row"><button data-site="printables">Printables</button><button data-site="makerworld">MakerWorld</button><button data-site="thangs">Thangs</button><button data-site="cults">Cults</button><button id="tv">Thingiverse</button></p>
  <p class="small">The sites open in the Models tab. Use a model's “open in slicer” button there, then come back to this tab. Thingiverse results appear here.</p>
  <div id="keyrow" hidden><div class="row"><input id="key" type="password" placeholder="Thingiverse app token" aria-label="Thingiverse app token"><button id="savekey">Save</button></div>
   <p class="small">Free: create an app at thingiverse.com/developers and copy its App Token. It is stored unencrypted in this app's settings folder.</p></div>
  <button id="changekey" hidden>Change the Thingiverse key</button><div id="files" hidden></div><div id="things"></div></div>
 <div id="photo"><div class="label">Photo</div><div id="drop" tabindex="0" role="button" aria-label="Choose a photo"><span>Drop a photo here, or click to choose one</span></div>
  <input id="photofile" type="file" accept="image/*" hidden>
  <label for="words">What do you want?</label><textarea id="words" placeholder="For example: a round coaster of my dog's face with a thin black border"></textarea>
  <div class="row"><div style="flex:2"><label for="kind">Make</label><select id="kind"><option value="relief">Flat color relief</option><option value="figure">Simple 3D figure (experimental)</option><option value="part">Functional part</option></select></div>
   <div style="flex:1"><label for="size">Longest side, mm</label><input id="size" type="number" min="10" max="256" value="80"></div></div>
  <div class="label">Spools it may use</div><div id="may" class="spools"></div>
  <p><button id="create" class="main">Create model</button></p><p class="small">Create model sends the photo and description to Claude. Nothing is sent before that.</p>
  <div id="made" hidden><div class="pictures"><img id="top" alt="The model from above"><img id="tilt" alt="The model at an angle"></div><p id="summary"></p><p id="facts" class="small"></p>
   <label for="change">Change something</label><div class="row"><input id="change" placeholder="For example: make the ears larger"><button id="revise">Change</button></div>
   <p><button id="plate" class="main">Use this model</button></p></div></div>
</section>
<div class="side">
<section><h2>2. Choose how it prints</h2>
 <p id="what" style="margin:0"></p><div id="plates" class="row" hidden><label for="which" style="margin:8px 0">Plate</label><select id="which" style="width:auto"></select></div>
 <div id="how"><div class="label">Print head</div><div class="pick" id="head"><button data-v="0.4"><b>0.4 mm</b><span>standard</span></button><button data-v="0.2"><b>0.2 mm</b><span>finest detail, slower</span></button></div>
 <p id="headnote" class="note" hidden></p>
 <div class="label">Resolution</div><div class="pick" id="quality"><button data-v="finest"><b>Finest</b><span></span></button><button data-v="best"><b>Best</b><span></span></button><button data-v="faster"><b>Faster</b><span></span></button></div>
 <div class="label">AMS colors</div><div id="colors"></div>
 <details><summary>Build plate and supports</summary><label for="bed">Build plate on the printer</label><select id="bed"><option value="Textured PEI Plate">Textured PEI (comes with the P1S)</option><option value="High Temp Plate">Smooth PEI / High Temp</option><option value="Cool Plate">Smooth Cool Plate</option><option value="Supertack Plate">Cool Plate SuperTack</option><option value="Textured Cool Plate">Textured Cool Plate</option><option value="Engineering Plate">Engineering</option></select>
  <label for="supports">Supports</label><select id="supports"><option value="auto">Where the model needs them</option><option value="none">None</option></select></details>
 <p id="platenow" class="small"></p></div>
</section>
<section><h2>3. Print</h2>
 <div id="prepare"><button id="ready" class="main big">Get it ready</button><p class="small">Applies the best settings for these choices, in place of those in Prepare, and slices the model.</p></div>
 <div id="done" hidden><img id="picture" alt="The sliced model"><p id="cost"></p><p id="detail" class="small" style="margin:0 0 12px"></p>
  <button id="print" class="main big">Print…</button><p class="small">Opens the Print window. Nothing prints until you press Send there.</p><button id="layers">Look at the layers</button></div>
</section></div></main>
<script>
const $=id=>document.getElementById(id),send=(d,more)=>orca.postMessage(Object.assign({do:d},more)),all=(q,f)=>document.querySelectorAll(q).forEach(f);
const el=(t,c,x)=>{const e=document.createElement(t);if(c)e.className=c;if(x!=null)e.textContent=x;return e};
const LAYER={"0.4":{finest:"0.08 mm layers",best:"0.12 mm layers",faster:"0.20 mm layers"},"0.2":{finest:"0.06 mm layers",best:"0.08 mm layers",faster:"0.10 mm layers"}};
let photo=null,now={spools:[],slots:[],names:[]},busy=false,from="file",head=null,quality="best",use={},mine={},may=null,hasKey=false,sliced=false;
const status=(t,bad)=>{$("status").textContent=t||"";$("status").className=bad?"bad":""};
const usable=s=>s.loaded&&s.type;
function apart(a,b){const c=x=>[1,3,5].map(i=>parseInt(x.substr(i,2),16)),[r,g,u]=c(a),[R,G,U]=c(b),m=(r+R)/2;return(2+m/256)*(r-R)**2+4*(g-G)**2+(2+(255-m)/256)*(u-U)**2}
function pressed(id,v){all("#"+id+" button",b=>b.setAttribute("aria-pressed",b.dataset.v==v))}
function stale(){sliced=false;draw()}
function dot(c){const d=el("span","dot");d.style.background=c||"transparent";return d}
function spool(s,on,f){const b=el("button","spool"),name=s.name+" "+(s.loaded?s.type||"not set":"empty");b.append(dot(s.color),el("span","",name));b.disabled=busy||!usable(s);b.title=s.loaded&&!s.type?"Set this spool's material in the Device tab first":name+" "+(s.color||"");b.setAttribute("aria-pressed",on);b.onclick=f;return b}
function draw(){
 for(const v of["file","find","photo"])$(v).hidden=v!=from;pressed("from",from);pressed("head",head);pressed("quality",quality);
 all("#quality button",b=>b.lastElementChild.textContent=LAYER[head||"0.4"][b.dataset.v]);
 const ok=now.spools.filter(usable),n=now.names.length;
 $("what").textContent=now.sliced?"A file that is already sliced. Its print head, resolution and colors are fixed.":!n?"Nothing on the plate yet. Start with step 1.":(n==1?now.names[0]:n+" models")+(now.size?" — "+now.size.map(x=>x.toFixed(0)).join(" × ")+" mm":"");
 $("how").hidden=!!now.sliced;$("plates").hidden=!(now.plates>1);
 if(now.plates>1){$("which").replaceChildren(...Array.from({length:now.plates},(_,i)=>{const o=el("option","",i+1);o.value=i;return o}));$("which").value=now.plate}
 const wrong=now.fitted&&head&&now.fitted!=head;$("headnote").hidden=!wrong;
 if(wrong)$("headnote").textContent="The printer is set to its "+now.fitted+" mm head. Fit the "+head+" mm head, then choose it in the Device tab under Printer Parts. You can get the print ready before that.";
 $("colors").replaceChildren(...now.slots.map((c,i)=>{const r=el("div","color"),box=el("div","spools");box.append(...now.spools.map(s=>spool(s,use[c.n]==s.n,()=>{use[c.n]=mine[c.n]=s.n;stale()})));r.append(dot(c.color),el("span","","Color "+(i+1)),box);return r}));
 if(!now.spools.length)$("colors").replaceChildren(el("p","note",now.link?"The printer reports no AMS spools. Check the AMS in the Device tab.":"Press Connect at the top to see the printer's spools."));else if(!now.slots.length)$("colors").replaceChildren(el("p","small","Your model's colors appear here, each matched to the closest spool."));
 $("may").replaceChildren(...now.spools.map(s=>spool(s,(may||ok.map(x=>x.n)).includes(s.n),()=>{const m=new Set(may||ok.map(x=>x.n));m.has(s.n)?m.delete(s.n):m.add(s.n);may=[...m];draw()})));
 $("platenow").textContent="Build plate: "+$("bed").selectedOptions[0].textContent+". Supports: "+$("supports").selectedOptions[0].textContent.toLowerCase()+".";
 $("prepare").hidden=sliced||!!now.sliced;$("done").hidden=!(sliced||now.sliced);$("picture").hidden=!sliced||!$("picture").getAttribute("src");
 if(now.sliced){$("cost").textContent="Ready to print";$("detail").textContent=""}
 $("keyrow").hidden=hasKey||from!="find"||!$("keyrow").dataset.ask;$("changekey").hidden=!hasKey;
 all("button,select",b=>{if(b.id!="stop"&&!b.classList.contains("spool"))b.disabled=busy});$("stop").hidden=!busy;
 $("ready").disabled=busy||!n||!now.spools.length;$("create").disabled=busy||!ok.length}
// The light: green or red for a fresh answer, gray when there is none.
let heard=0;
function light(on){heard=on==null?0:Date.now();const l=$("link"),text=on==null?"Checking printer…":on?"Printer connected":"Printer not connected";
 $("connect").hidden=on!==false;l.className=on==null?"":on?"on":"off";if(l.textContent!=text)l.textContent=text}
setInterval(()=>{if(heard&&Date.now()-heard>20000)light(null);if(!document.hidden&&!busy)send("link")},4000);
function show(m){light(m.link);const was=JSON.stringify([now.names,now.slots.map(s=>s.n),now.plate,now.size]);now=m;if(!head)head=m.fitted=="0.2"?"0.2":"0.4";
 const ok=now.spools.filter(usable),same=was==JSON.stringify([now.names,now.slots.map(s=>s.n),now.plate,now.size]);
 if(!same){mine={};sliced=false}match(ok);
 if(may)may=may.filter(n=>ok.some(s=>s.n==n));draw()}
// The person's own picks stay. The others get the closest spool, all of the one material that comes closest overall.
function match(ok){const kind=s=>s.type.split("-")[0],near=(c,from)=>from.reduce((a,b)=>apart(b.color,c.color)<apart(a.color,c.color)?b:a);
 for(const n in mine)if(!ok.some(s=>s.n==mine[n]))delete mine[n];use=Object.assign({},mine);
 const rest=now.slots.filter(c=>!use[c.n]),fixed=ok.find(s=>Object.values(mine).includes(s.n));if(!ok.length||!rest.length)return;
 const kinds=fixed?[kind(fixed)]:[...new Set(ok.map(kind))],cost=k=>rest.reduce((t,c)=>t+Math.sqrt(apart(near(c,ok.filter(s=>kind(s)==k)).color,c.color)),0);
 const best=kinds.reduce((a,b)=>cost(b)<cost(a)?b:a);for(const c of rest)use[c.n]=near(c,ok.filter(s=>kind(s)==best)).n}
function load(f){if(!f)return;const r=new FileReader();r.onload=()=>{const i=new Image();i.onerror=()=>status("That file could not be read as a photo.",true);
 i.onload=()=>{const k=Math.min(1,1400/Math.max(i.width,i.height)),c=document.createElement("canvas");c.width=Math.round(i.width*k);c.height=Math.round(i.height*k);
  const g=c.getContext("2d");g.fillStyle="#fff";g.fillRect(0,0,c.width,c.height);g.drawImage(i,0,0,c.width,c.height);photo=c.toDataURL("image/jpeg",.9);
  const p=new Image();p.src=photo;p.alt="Your photo";$("drop").replaceChildren(p);status("")};i.src=r.result};r.readAsDataURL(f)}
all("#from button",b=>b.onclick=()=>{from=b.dataset.v;draw()});all("#head button",b=>b.onclick=()=>{head=b.dataset.v;stale()});all("#quality button",b=>b.onclick=()=>{quality=b.dataset.v;stale()});
$("bed").onchange=$("supports").onchange=stale;$("which").onchange=()=>send("plates",{plate:$("which").value});
$("open").onclick=()=>send("open");$("drop").onclick=()=>$("photofile").click();$("drop").onkeydown=e=>{if(e.key=="Enter"||e.key==" "){e.preventDefault();$("photofile").click()}};
$("photofile").onchange=e=>load(e.target.files[0]);addEventListener("dragover",e=>e.preventDefault());addEventListener("drop",e=>{e.preventDefault();from="photo";draw();load(e.dataTransfer.files[0])});
$("create").onclick=()=>{const ok=now.spools.filter(usable);send("create",{photo,words:$("words").value,kind:$("kind").value,size:$("size").value,head,filaments:ok.filter(s=>!may||may.includes(s.n)).map(s=>({n:s.n,type:s.type,color:s.color}))})};
$("revise").onclick=()=>send("revise",{words:$("change").value});$("plate").onclick=()=>send("plate");
$("picture").onload=()=>$("print").scrollIntoView({block:"end"});$("ready").onclick=()=>send("ready",{head,quality,bed:$("bed").value,supports:$("supports").value,spools:use});$("print").onclick=()=>send("print");$("layers").onclick=()=>send("layers");
$("connect").onclick=()=>send("connect",{head});$("stop").onclick=()=>{status("Stopping…");send("cancel")};
$("savekey").onclick=()=>{send("key",{key:$("key").value});$("key").value=""};$("changekey").onclick=()=>{hasKey=false;$("keyrow").dataset.ask=1;draw()};
$("tv").onclick=()=>{if(hasKey)send("find",{words:$("words2").value});else{$("keyrow").dataset.ask=1;draw();$("key").focus()}};
all("[data-site]",b=>b.onclick=()=>send("site",{site:b.dataset.site,words:$("words2").value}));
document.addEventListener("visibilitychange",()=>{if(!document.hidden&&!busy)send("refresh")});addEventListener("focus",()=>{if(!busy)send("refresh")});
function showFiles(f){const r=el("div","row");r.append(...f.files.map(x=>{const b=el("button","",x.name+" ("+x.mb+" MB)");b.onclick=()=>send("take",{id:f.id,file:x.id});return b}));
 $("files").replaceChildren(el("p","",f.name+" — license: "+f.license+". Choose a file:"),r);$("files").hidden=false;$("files").scrollIntoView({block:"nearest"})}
orca.onMessage(m=>{if(typeof m=="string")m=JSON.parse(m);
 if("busy" in m){busy=!!m.busy;if(busy)status("Working…");else if(!$("status").classList.contains("bad"))status("");draw()}
 if(m.progress)status(m.progress);if(m.problem)status(m.problem,true);
 if("key" in m){hasKey=m.key;draw()}
 if(m.chosen){head=m.chosen.head||null;quality=m.chosen.quality||"best";if(m.chosen.bed)$("bed").value=m.chosen.bed}
 if(m.missing&&m.missing.length)status("Photo models need a program that is not on this Mac: "+m.missing.join(", ")+".",true);
 if(m.now)show(m.now);
 if("link" in m){light(m.link);if(m.link!=now.link&&!busy)send("refresh")}
 if(m.model){$("made").hidden=false;$("top").src=m.model.pictures[0];$("tilt").src=m.model.pictures[1];$("summary").textContent=m.model.summary;
  $("facts").textContent=m.model.size+" · "+m.model.colors.length+(m.model.colors.length==1?" color":" colors")+(m.model.supports?" · needs supports":"");$("change").value=""}
 if(m.sliced){sliced=true;if(m.sliced.picture)$("picture").src=m.sliced.picture;else $("picture").removeAttribute("src");$("cost").textContent=m.sliced.time+" · "+m.sliced.grams+" g";
  $("detail").textContent=m.sliced.settings+" · "+m.sliced.layers+" layers · "+m.sliced.spools.join(", ")+(m.sliced.support?" · with supports":"");draw();$("print").scrollIntoView({block:"end"})}
 if(m.files)showFiles(m.files);
 if(m.found){$("files").hidden=true;$("things").replaceChildren(...m.found.map(t=>{const b=el("button","thing"),i=el("img");i.alt="";if(t.picture)i.src=t.picture;b.append(i,el("div","",t.name),el("div","small","by "+t.by+(t.likes!=null?" · "+t.likes+" likes":"")));b.onclick=()=>send("take",{id:t.id});return b}));
  if(!m.found.length)status("Thingiverse found nothing for that.",true)}});
draw();send("start");
</script></body></html>"""
