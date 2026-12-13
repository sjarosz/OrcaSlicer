# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Create and Print"
# description = "Makes a printable model from a photo and a description with Claude, finds shared models, and takes both to the Print window."
# author = "Steven Jarosz"
# version = "0.1.0"
# ///
"""The Create tab.

From a photo: the page hands over the photo and the description, Claude Code (the `claude` command, with
only its Read tool, in a folder that holds nothing but this job) writes an OpenSCAD model with one part per
filament, OpenSCAD renders it, and Claude compares the picture with the photo once and corrects it. The parts
go onto a plate as one object, which is sliced, and Print opens the app's own Print window: nothing prints
until the person presses its button.

Find a model: Thingiverse through its official API with the person's own key; the other sites have none, so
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

class CreatePage(orca.pages.PagesPluginCapabilityBase):
    def __init__(self):
        super().__init__()
        self.jobs, self.worker, self.running, self.stopped = queue.Queue(), None, None, False
        self.model = None   # the latest model: folder, scad, request, parts, summary, supports

    def get_name(self):
        return "Create"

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
        if do not in ("start", "colors", "create", "revise", "plate", "print", "key", "find", "take", "site"):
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
        missing = [name for name in TOOLS if not find(name)]
        self.post_message({"key": bool(self.settings().get("thingiverse_key")), "missing": missing})
        self.show_colors()

    def show_colors(self):
        self.post_message({"colors": [{"n": f["filament_slot"], "type": f["type"], "color": f["colour"][:7]}
                                      for f in command("filament_list")["filaments"] if not f.get("mixed")]})

    def do_colors(self, _):
        self.say("Reading the AMS…")
        command("filament_sync_ams", {"mode": "overwrite"})
        self.show_colors()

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
        prompt = (f"{photo}Design a model for a 3D printer with a 0.4 mm nozzle: {KINDS[kind]}\n\n"
                  f"What the person asked for:\n<description>\n{words or 'A good likeness of the subject of the photo.'}\n</description>\n\n"
                  f"Size: {measured}the longest side is {size:g} mm.\nThe filaments, each a part of the same model:\n{slots}\n\n"
                  "Write one OpenSCAD file:\n"
                  f'- It starts with part = "f{filaments[0]["n"]}"; and renders only that filament\'s geometry for each of the names above.\n'
                  "- Use the filaments whose colors suit the subject; leave one out if it has no use. Parts touch and don't overlap.\n"
                  "- No detail narrower than 0.8 mm. Everything is one connected solid resting on z=0.\n"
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
        title = re.sub(r"\s+", " ", title)[:40].strip() or "Photo model"
        path = os.path.join(folder, "model.3mf")
        write_3mf(path, title, parts)
        self.model = {"folder": folder, "prompt": prompt, "filaments": filaments, "path": path, "kind": kind, "title": title,
                      "supports": answer["supports"]}
        pictures = []
        for name in ("top.png", "tilt.png"):
            with open(os.path.join(folder, name), "rb") as f:
                pictures.append("data:image/png;base64," + base64.b64encode(f.read()).decode())
        self.post_message({"model": {"summary": answer["summary"], "pictures": pictures, "supports": answer["supports"],
                                     "size": " × ".join(f"{s:.1f}" for s in size) + " mm", "filaments": [n for n, _ in parts]}})

    # -- to the printer

    def import_and_slice(self, path, options):
        self.say("Placing it on the plate…")
        if command("object_list")["total"]:
            command("plate_add")
        before = {o["id"] for p in command("object_list")["plates"] for o in p["objects"]}
        reply = command("project_import", {"paths": [path]})
        if reply.get("status") == "blocked_by_dialog":
            raise Problem("OrcaSlicer has a question about this file. Answer it, then slice and print from Prepare.")
        added = [o for p in command("object_list")["plates"] for o in p["objects"] if o["id"] not in before]
        if not added:
            raise Problem("Nothing was added to the plate.")
        for o in added:
            if options:
                command("settings_set", {"type": "process", "target": "object", "object": o["index"], "values": options})
        self.say("Slicing…")
        reply = command("plate_slice", {"preview": True})
        plate = (reply.get("plates") or [{}])[0]
        if plate.get("outcome") != "ok":
            raise Problem(f"It could not be sliced: {json.dumps(plate or reply)[:300]}")
        self.post_message({"sliced": {"time": plate["time"], "grams": plate["filament_g"],
                                      "filaments": [f["slot"] for f in plate["filaments"] if f["g"] > 0]}})

    def do_plate(self, _):
        if not self.model:
            raise Problem("Create a model first.")
        options = {"layer_height": "0.12"} if self.model["kind"] == "relief" else {}
        if self.model["supports"]:
            options["enable_support"] = "1"
        self.import_and_slice(self.model["path"], options)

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
        self.import_and_slice(path, {})


@orca.plugin
class CreateAndPrint(orca.base):
    def register_capabilities(self):
        programs = [path for path in map(find, TOOLS) if path]
        orca.request_permissions(process=programs, network=[API, CDN], threading=True, tools=True)
        orca.register_capability(CreatePage)


PAGE = r"""<!doctype html><html><head><meta charset="utf-8"><style>
*{box-sizing:border-box}
body{margin:0;font:14px/1.45 -apple-system,system-ui,sans-serif;background:var(--orca-bg,#fff);color:var(--orca-fg,#222)}
main{max-width:1060px;margin:0 auto;padding:24px;display:grid;gap:20px;grid-template-columns:minmax(0,1fr) minmax(0,1fr)}
h1{font-size:20px;margin:0}h2{font-size:15px;margin:0 0 10px}
section{border:1px solid var(--orca-border,#8885);border-radius:10px;padding:16px}
.wide{grid-column:1/-1}
label{display:block;margin:12px 0 4px;font-weight:600}
textarea,input,select{width:100%;font:inherit;color:inherit;background:transparent;border:1px solid var(--orca-border,#8888);border-radius:6px;padding:8px}
select option{color:#222}textarea{min-height:90px;resize:vertical}
button{font:inherit;padding:8px 14px;border-radius:6px;border:1px solid var(--orca-border,#8888);background:transparent;color:inherit;cursor:pointer}
button.main{background:#009688;border-color:#009688;color:#fff;font-weight:600}
button:disabled{opacity:.45;cursor:default}button:focus-visible,input:focus-visible,textarea:focus-visible,#drop:focus-visible{outline:2px solid #009688;outline-offset:1px}
.row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}.row>input{flex:1;min-width:160px;width:auto}
#drop{border:2px dashed var(--orca-border,#8888);border-radius:8px;min-height:150px;display:grid;place-items:center;cursor:pointer;text-align:center;padding:8px}
#drop img{max-width:100%;max-height:240px;border-radius:4px}
.chip{display:inline-flex;align-items:center;gap:6px;margin:0;font-weight:400;border:1px solid var(--orca-border,#8888);border-radius:16px;padding:4px 10px}
.chip input{width:auto}.dot{width:16px;height:16px;border-radius:50%;border:1px solid #8888}
.pictures{display:grid;grid-template-columns:1fr 1fr;gap:8px}.pictures img{width:100%;border-radius:6px}
.small{font-size:12.5px;opacity:.75}
#bar{position:sticky;top:0;z-index:1;background:var(--orca-bg,#fff);border-bottom:1px solid var(--orca-border,#8885);padding:10px 24px;display:flex;gap:12px;align-items:center;min-height:54px}
#status{flex:1}#status.bad{color:#d9480f;font-weight:600}
#things{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:12px;margin-top:12px}
.thing{text-align:left;padding:8px}.thing img{width:100%;aspect-ratio:4/3;object-fit:cover;border-radius:4px;background:#8883}
[hidden]{display:none!important}@media(max-width:800px){main{grid-template-columns:1fr}}
</style></head><body>
<div id="bar"><h1>Create</h1><div id="status" role="status"></div><button id="stop" hidden>Stop</button></div>
<main>
<section><h2>From a photo</h2>
 <div id="drop" tabindex="0" role="button" aria-label="Choose a photo"><span>Drop a photo here, or click to choose one</span></div>
 <input id="file" type="file" accept="image/*" hidden>
 <label for="words">What do you want?</label>
 <textarea id="words" placeholder="For example: a round coaster of my dog's face with a thin black border"></textarea>
 <div class="row"><div style="flex:2"><label for="kind">Make</label><select id="kind">
   <option value="relief">Flat color relief</option><option value="figure">Simple 3D figure (experimental)</option><option value="part">Functional part</option></select></div>
  <div style="flex:1"><label for="size">Longest side, mm</label><input id="size" type="number" min="10" max="256" value="80"></div></div>
 <label>Filaments to use</label><div id="colors" class="row"></div>
 <p class="row"><button id="ams">Read the AMS</button><span class="small">Replaces the project's filament list with your spools.</span></p>
 <p><button id="create" class="main">Create model</button></p>
 <p class="small">Create model sends the photo and description to Claude. Nothing is sent before that.</p>
</section>
<section><h2>Result</h2>
 <p id="none" class="small">Your model will appear here.</p>
 <div id="result" hidden><div class="pictures"><img id="top" alt="The model from above"><img id="tilt" alt="The model at an angle"></div>
  <p id="summary"></p><p id="facts" class="small"></p>
  <label for="change">Change something</label><div class="row"><input id="change" placeholder="For example: make the ears larger"><button id="revise">Change</button></div>
  <p><button id="plate" class="main">Put on plate and slice</button></p></div>
 <div id="ready" hidden><p id="cost"></p><button id="print" class="main">Print…</button>
  <p class="small">Opens the Print window. Check the colors there; nothing prints until you press Send.</p></div>
</section>
<section class="wide"><h2>Find a model</h2>
 <div class="row"><input id="find" placeholder="What are you looking for?" aria-label="What are you looking for?"><button id="tv" class="main">Search Thingiverse</button>
  <button data-site="printables">Printables</button><button data-site="makerworld">MakerWorld</button><button data-site="thangs">Thangs</button><button data-site="cults">Cults</button></div>
 <p class="small">Thingiverse results appear here. The other sites open in the Models tab, where their “open in slicer” button brings the model into Prepare.</p>
 <div id="keyrow" class="row"><input id="key" type="password" placeholder="Thingiverse app token" aria-label="Thingiverse app token"><button id="savekey">Save</button>
  <span class="small">Free: create an app at thingiverse.com/developers and copy its App Token. It is stored unencrypted in this app's settings folder.</span></div>
 <p><button id="changekey" hidden>Change the Thingiverse key</button></p>
 <div id="files" hidden></div><div id="things"></div>
</section></main>
<script>
const $=id=>document.getElementById(id),send=(d,more)=>orca.postMessage(Object.assign({do:d},more));
let photo=null,colors=[],busy=false,hasModel=false;
const status=(t,bad)=>{$("status").textContent=t||"";$("status").className=bad?"bad":""};
function setBusy(b){busy=b;document.querySelectorAll("button").forEach(x=>{if(x.id!="stop")x.disabled=b});$("stop").hidden=!b}
function load(f){if(!f)return;const r=new FileReader();r.onload=()=>{const i=new Image();i.onerror=()=>status("That file could not be read as a photo.",true);
 i.onload=()=>{const k=Math.min(1,1400/Math.max(i.width,i.height)),c=document.createElement("canvas");c.width=Math.round(i.width*k);c.height=Math.round(i.height*k);
  const g=c.getContext("2d");g.fillStyle="#fff";g.fillRect(0,0,c.width,c.height);g.drawImage(i,0,0,c.width,c.height);photo=c.toDataURL("image/jpeg",.9);
  const p=new Image();p.src=photo;p.alt="Your photo";$("drop").replaceChildren(p);status("")};i.src=r.result};r.readAsDataURL(f)}
$("drop").onclick=()=>$("file").click();$("drop").onkeydown=e=>{if(e.key=="Enter"||e.key==" "){e.preventDefault();$("file").click()}};
$("file").onchange=e=>load(e.target.files[0]);addEventListener("dragover",e=>e.preventDefault());addEventListener("drop",e=>{e.preventDefault();load(e.dataTransfer.files[0])});
function showColors(){$("colors").replaceChildren(...colors.map(c=>{const l=document.createElement("label"),i=document.createElement("input"),d=document.createElement("span"),t=document.createElement("span");
 l.className="chip";i.type="checkbox";i.checked=true;i.value=c.n;d.className="dot";d.style.background=c.color;t.textContent=c.n+" "+c.type+" "+c.color;l.append(i,d,t);return l}))}
const chosen=()=>colors.filter(c=>document.querySelector('#colors input[value="'+c.n+'"]').checked);
$("ams").onclick=()=>send("colors");
$("create").onclick=()=>send("create",{photo,words:$("words").value,kind:$("kind").value,size:$("size").value,filaments:chosen()});
$("revise").onclick=()=>send("revise",{words:$("change").value});$("plate").onclick=()=>send("plate");$("print").onclick=()=>send("print");
$("stop").onclick=()=>{status("Stopping…");send("cancel")};
$("savekey").onclick=()=>{send("key",{key:$("key").value});$("key").value=""};$("changekey").onclick=()=>{$("keyrow").hidden=false;$("changekey").hidden=true};
$("tv").onclick=()=>send("find",{words:$("find").value});$("find").onkeydown=e=>{if(e.key=="Enter"&&!busy)send("find",{words:$("find").value})};
document.querySelectorAll("[data-site]").forEach(b=>b.onclick=()=>send("site",{site:b.dataset.site,words:$("find").value}));
function showFiles(f){const box=$("files"),h=document.createElement("p");h.textContent=f.name+" — license: "+f.license+". Choose a file to put on the plate:";
 const r=document.createElement("div");r.className="row";r.append(...f.files.map(x=>{const b=document.createElement("button");b.textContent=x.name+" ("+x.mb+" MB)";b.onclick=()=>send("take",{id:f.id,file:x.id});return b}));
 box.replaceChildren(h,r);box.hidden=false;box.scrollIntoView({block:"nearest"})}
orca.onMessage(m=>{if(typeof m=="string")m=JSON.parse(m);
 if("busy" in m){setBusy(!!m.busy);if(m.busy)status("Working…");else if(!$("status").classList.contains("bad"))status("")}
 if(m.progress)status(m.progress);if(m.problem)status(m.problem,true);
 if("key" in m){$("keyrow").hidden=m.key;$("changekey").hidden=!m.key}
 if(m.missing&&m.missing.length)status("Not found on this Mac: "+m.missing.join(", ")+". Create model needs both.",true);
 if(m.colors){colors=m.colors;showColors()}
 if(m.model){$("none").hidden=true;$("result").hidden=false;$("ready").hidden=true;$("top").src=m.model.pictures[0];$("tilt").src=m.model.pictures[1];$("summary").textContent=m.model.summary;
  $("facts").textContent=m.model.size+" · filaments "+m.model.filaments.join(", ")+(m.model.supports?" · needs supports":" · no supports");$("change").value=""}
 if(m.sliced){$("none").hidden=true;$("ready").hidden=false;$("cost").textContent="Sliced: "+m.sliced.time+", "+m.sliced.grams+" g, filaments "+m.sliced.filaments.join(", ")+"."}
 if(m.files)showFiles(m.files);
 if(m.found){$("files").hidden=true;$("things").replaceChildren(...m.found.map(t=>{const b=document.createElement("button"),i=document.createElement("img"),n=document.createElement("div"),s=document.createElement("div");
  b.className="thing";i.alt="";if(t.picture)i.src=t.picture;n.textContent=t.name;s.className="small";s.textContent="by "+t.by+(t.likes!=null?" · "+t.likes+" likes":"");b.append(i,n,s);b.onclick=()=>send("take",{id:t.id});return b}));
  if(!m.found.length)status("Thingiverse found nothing for that.",true)}});
send("start");
</script></body></html>"""
