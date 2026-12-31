"use strict";
const shader = effect.addFragmentShader(Effect.MapTexture | Effect.TransformColorspace, "hdr.frag");

// KWin gives a scripted effect one still picture of the window, so take a new
// one each time the window is drawn; without this the screen freezes.
function refresh(w) {
    if (w.deleted) return;
    if (w.rlpHdr) cancel(w.rlpHdr);
    w.rlpHdr = set({ window: w, duration: 1, type: Effect.Shader, fragmentShader: shader, to: 1 });
}

function apply(w) {
    if (!/resolve/i.test(w.windowClass) || !/^DaVinci Resolve/.test(w.caption) || w.rlpHdr) return;
    refresh(w);
    w.windowDamaged.connect(refresh);
}
effects.windowClosed.connect(w => {
    if (!w.rlpHdr) return;
    w.windowDamaged.disconnect(refresh);
    cancel(w.rlpHdr);
    w.rlpHdr = 0;
});
effects.windowAdded.connect(apply);
effects.stackingOrder.forEach(apply);
