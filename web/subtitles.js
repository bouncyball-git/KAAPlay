// Text subtitles (SubRip, ASS, WebVTT, mov_text): C++ sends each as it reads it, ahead of its time
// ({token, key, start, end, text}); this shows the ones whose time has come, by the player's clock.
// Bitmap subtitles (PGS, DVB, DVD) don't come here: they travel with the pictures (renderer.js).

const DEFAULT_SECONDS = 5;  // a subtitle without an end shows until the next, or this long

export class TextSubtitles {
    constructor(element) {
        this.element = element;
        this.token = null;
        this.events = new Map();  // key -> {start, end, text}
        this.sorted = [];
        this.shown = '';
    }

    // A new file (or the same opened again with other tracks): what was kept goes.
    reset(token) {
        this.token = token;
        this.events.clear();
        this.sorted = [];
        this.show('');
    }

    add(event) {
        if (event.token !== this.token || this.events.has(event.key)) return;
        this.events.set(event.key, event);
        this.sorted = [...this.events.values()].sort((a, b) => a.start - b.start);
    }

    // The text for media time t (null: show nothing).
    textAt(t) {
        if (t === null || t === undefined) return '';
        const lines = [];
        for (let i = 0; i < this.sorted.length; i++) {
            const e = this.sorted[i];
            if (e.start > t) break;
            const next = this.sorted[i + 1];
            const end = e.end ?? Math.min(e.start + DEFAULT_SECONDS, next ? next.start : Infinity);
            if (t < end) lines.push(e.text);
        }
        return lines.join('\n');
    }

    update(t) { this.show(this.textAt(t)); }

    show(text) {
        if (text === this.shown) return;
        this.shown = text;
        this.element.textContent = text;
        this.element.hidden = !text;
    }
}
