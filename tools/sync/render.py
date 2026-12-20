"""Import clips into Resolve and render each one to ProRes + PCM .mov.

    RESOLVE_SCRIPT_LIB=/opt/resolve/libs/Fusion/fusionscript.so \
        python3 tools/sync/render.py [--fps 25] [--start FRAME] [--keep] OUTDIR FILE...

Resolve must be running.  Works in a throwaway project that is deleted again at
the end (unless --keep).  OUTDIR must be somewhere Resolve may write (not a
sandboxed /tmp, not a hidden dir like ~/.cache: AddRenderJob refuses it).
Then: python3 tools/sync/measure.py OUTDIR/*.mov
"""
import argparse
import os
import sys
import time

sys.path.append("/opt/resolve/Developer/Scripting/Modules")
import DaVinciResolveScript as dvr  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument("--fps", default="25")
ap.add_argument("--start", type=int, default=0, help="render from this frame on")
ap.add_argument("--keep", action="store_true", help="keep the test project")
ap.add_argument("outdir")
ap.add_argument("files", nargs="+")
a = ap.parse_args()

resolve = dvr.scriptapp("Resolve")
if not resolve:
    sys.exit("Resolve is not running (or scripting is disabled)")
pm = resolve.GetProjectManager()
name = f"rlp-synctest-{os.getpid()}"
proj = pm.CreateProject(name)
if not proj:
    sys.exit(f"could not create project {name}")
for k in ("timelineFrameRate", "timelinePlaybackFrameRate"):
    if not proj.SetSetting(k, a.fps):
        sys.exit(f"could not set {k}={a.fps}")
mp = proj.GetMediaPool()
codecs = proj.GetRenderCodecs("mov") or {}
codec = next((k for d, k in codecs.items() if "Proxy" in d), None) or "ProRes422P"

try:
    for f in a.files:
        f = os.path.abspath(f)
        items = mp.ImportMedia([f])
        if not items:
            print(f"{os.path.basename(f)} | NOT IMPORTED")
            continue
        clip = items[0]
        p = clip.GetClipProperty()
        print(" | ".join([os.path.basename(f), p.get("Type", "?"), p.get("Video Codec", "?"),
                          p.get("Audio Codec", "?"), str(p.get("Audio Ch", "?")),
                          p.get("Duration", "?")]))
        tl = mp.CreateTimelineFromClips(os.path.basename(f), [clip])
        if not tl:
            print("   no timeline")
            continue
        proj.SetCurrentTimeline(tl)
        if not proj.SetCurrentRenderFormatAndCodec("mov", codec):
            sys.exit("Resolve refused the render format (a dialog open in its window?)")
        tag = os.path.basename(f) + (f".mid{a.start}" if a.start else ".render")
        settings = {"TargetDir": os.path.abspath(a.outdir), "CustomName": tag,
                    "ExportVideo": True, "ExportAudio": True}
        if a.start:
            settings.update({"SelectAllFrames": False,
                             "MarkIn": tl.GetStartFrame() + a.start,
                             "MarkOut": tl.GetEndFrame() - 1})
        else:
            settings["SelectAllFrames"] = True
        proj.SetRenderSettings(settings)
        job = proj.AddRenderJob()
        if not job:  # also happens for audio-only clips
            print("   AddRenderJob failed (OUTDIR not writable for Resolve? clip has no video?)")
            continue
        proj.StartRendering(job)
        while proj.IsRenderingInProgress():
            time.sleep(0.5)
        st = proj.GetRenderJobStatus(job)
        if st.get("JobStatus") != "Complete":
            print(f"   render: {st}")
        proj.DeleteRenderJob(job)
finally:
    if not a.keep:
        pm.CloseProject(proj)
        pm.DeleteProject(name)
