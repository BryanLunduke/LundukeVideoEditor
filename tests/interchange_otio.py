#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# FW5: read the exported EDL, FCPXML and OTIO back with OpenTimelineIO (an
# independent reader). Skipped (77) when opentimelineio and its cmx_3600 and
# fcpx_xml adapters aren't installed; it is a test-only check, not a
# dependency of the editor.
import shutil
import subprocess
import sys
import tempfile

try:
    import opentimelineio as otio
except ImportError:
    print("opentimelineio not installed: skipped")
    sys.exit(77)

names = otio.adapters.available_adapter_names()
if "cmx_3600" not in names or "fcpx_xml" not in names:
    print("otio cmx_3600 / fcpx_xml adapters not installed: skipped")
    sys.exit(77)

out = tempfile.mkdtemp(prefix="lve-otio-check-")
media = None
try:
    run = subprocess.run([sys.argv[1], out], capture_output=True, text=True)
    if run.returncode != 0:
        print(run.stderr)
        sys.exit(1)
    media = run.stdout.strip()

    def items(track):
        r = []
        for c in track:
            if isinstance(c, otio.schema.Transition):
                r.append(("T", c.in_offset.to_frames(), c.out_offset.to_frames()))
            else:
                r.append((type(c).__name__, c.name, c.range_in_parent().start_time.to_frames(), c.duration().to_frames()))
        return r

    t = otio.adapters.read_from_file(out + "/edit.otio")
    tracks = list(t.tracks)
    assert [x.name for x in tracks] == ["Video 1", "Video 2", "Audio 1"], [x.name for x in tracks]
    assert tracks[2].kind == "Audio"
    v1 = items(tracks[0])
    assert v1 == [("Gap", "", 0, 12), ("Clip", "Interview A.mkv", 12, 25), ("T", 0, 10),
                  ("Clip", "Cutaway B.mkv", 37, 25), ("Clip", "Interview A.mkv", 62, 20),
                  ("Clip", "Cutaway B.mkv", 82, 25)], v1
    fast = [c for c in tracks[0] if isinstance(c, otio.schema.Clip)][2]
    assert fast.effects and abs(fast.effects[0].time_scalar - 2.0) < 1e-9
    assert fast.source_range.start_time.to_frames() == 50
    assert t.duration().to_frames() == 107
    assert [m.name for m in t.tracks.markers] == ["Good take"]
    assert tracks[0][1].media_reference.target_url.endswith("/Interview%20A.mkv")

    f = otio.adapters.read_from_file(out + "/edit.fcpxml")
    tl = f if isinstance(f, otio.schema.Timeline) else next(iter(f.find_children(descended_from_type=otio.schema.Timeline)))
    lanes = {x.name: items(x) for x in tl.tracks}
    assert lanes["1"] == [("Gap", "", 0, 12), ("Clip", "Interview A.mkv", 12, 25), ("Clip", "Cutaway B.mkv", 37, 25),
                          ("Clip", "Interview A.mkv", 62, 20), ("Clip", "Cutaway B.mkv", 82, 25)], lanes["1"]
    assert lanes["2"] == [("Gap", "", 0, 20), ("Clip", "Cutaway B.mkv", 20, 20)], lanes["2"]
    assert lanes["-1"] == [("Gap", "", 0, 12), ("Clip", "Interview A.mkv", 12, 25)], lanes["-1"]

    # The CMX reader starts the timeline at the first event (01:00:00:12).
    e = otio.adapters.read_from_file(out + "/v1.edl", rate=25)
    ev = items(e.tracks[0])
    assert [x[0] for x in ev] == ["Clip", "T", "Clip", "Clip", "Clip"], ev
    assert ev[1] == ("T", 0, 10), ev
    assert [x[3] for x in ev if x[0] == "Clip"] == [25, 25, 20, 25], ev
    a = otio.adapters.read_from_file(out + "/a1.edl", rate=25)
    # AA: the stereo pair, one clip on each of A1 and A2.
    assert [(x.kind, len(x)) for x in a.tracks] == [("Audio", 1), ("Audio", 1)]

    # Nested sequences (fix 5): "Reel 1" at 5 (trimmed 5 in) and at 100 (2x).
    def stack_tracks(s):
        return {x.name: [(y.name, y.range_in_parent().start_time.to_frames(), y.source_range.start_time.to_frames(),
                          y.duration().to_frames()) for y in x] for x in s}
    reel_v = [("Interview A.mkv", 0, 0, 20), ("Cutaway B.mkv", 20, 10, 30)]
    reel_a = [("Interview A.mkv", 0, 0, 50)]
    t = otio.adapters.read_from_file(out + "/nested.otio")
    v, a = list(t.tracks)
    assert items(v) == [("Gap", "", 0, 5), ("Stack", "Reel 1", 5, 45), ("Gap", "", 50, 50), ("Stack", "Reel 1", 100, 25)], items(v)
    s1, s2 = [c for c in v if isinstance(c, otio.schema.Stack)]
    assert s1.source_range.start_time.to_frames() == 5 and s2.source_range.start_time.to_frames() == 0
    assert stack_tracks(s1) == {"Video 1": reel_v}, stack_tracks(s1)
    assert s2.effects and abs(s2.effects[0].time_scalar - 2.0) < 1e-9
    sa = [c for c in a if isinstance(c, otio.schema.Stack)][0]
    assert stack_tracks(sa) == {"Audio 1": reel_a}, stack_tracks(sa)
    assert t.duration().to_frames() == 125

    f = otio.adapters.read_from_file(out + "/nested.fcpxml")
    tl = f if isinstance(f, otio.schema.Timeline) else next(iter(f.find_children(descended_from_type=otio.schema.Timeline)))
    lanes = {x.name: x for x in tl.tracks}
    assert items(lanes["1"]) == items(v), items(lanes["1"])
    fs = [c for c in lanes["1"] if isinstance(c, otio.schema.Stack)][0]
    assert fs.source_range.start_time.to_frames() == 5 and fs.source_range.duration.to_frames() == 45
    assert stack_tracks(fs) == {"1": reel_v, "-1": reel_a}, stack_tracks(fs)

    # EDL: the reel's cuts, from the files themselves.
    e = otio.adapters.read_from_file(out + "/nested-v1.edl", rate=25)
    ev = [(c.name, c.source_range.start_time.to_frames(), c.duration().to_frames()) for c in e.tracks[0]]
    assert ev == [("Interview A.mkv", 5, 15), ("Cutaway B.mkv", 10, 30), ("", 0, 50), ("Interview A.mkv", 0, 10),
                  ("Cutaway B.mkv", 10, 15)], ev
    print("OTIO, FCPXML and EDL read back OK")
finally:
    shutil.rmtree(out, ignore_errors=True)
    if media and media.startswith(tempfile.gettempdir()):
        shutil.rmtree(media, ignore_errors=True)
