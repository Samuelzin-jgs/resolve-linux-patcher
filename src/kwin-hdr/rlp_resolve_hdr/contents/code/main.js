"use strict";
const shader = effect.addFragmentShader(Effect.MapTexture | Effect.TransformColorspace, "hdr.frag");

// shortcut: KWin sees only the title, "DaVinci Resolve Studio - <project>", so a
// project is HDR when its name says so; read the output gamma if that is not enough.
const hdrProject = /^DaVinci Resolve.* - .*HDR/i;

// KWin gives a scripted effect one still picture of the window, so take a new
// one each time the window is drawn; without this the screen freezes.
function refresh(w) {
    if (w.deleted) return;
    if (w.rlpHdr) cancel(w.rlpHdr);
    w.rlpHdr = hdrProject.test(w.caption)
        ? set({ window: w, duration: 1, type: Effect.Shader, fragmentShader: shader, to: 1 }) : 0;
}

function apply(w) {
    if (!/resolve/i.test(w.windowClass)) return;
    refresh(w);
    w.windowDamaged.connect(refresh);
}
effects.windowClosed.connect(w => {
    if (w.rlpHdr === undefined) return;
    w.windowDamaged.disconnect(refresh);
    if (w.rlpHdr) cancel(w.rlpHdr);
    w.rlpHdr = 0;
});
effects.windowAdded.connect(apply);
effects.stackingOrder.forEach(apply);
