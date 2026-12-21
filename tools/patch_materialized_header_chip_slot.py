#!/usr/bin/env python3
"""Give the header's CPU/GPU chip its own slot at the right end of the readouts.

The chip is pinned to the header's right edge (`right: 12`, see
`patch_materialized_gpu_audio_ui.py` and `patch_materialized_tracking_gpu_optin.py`),
on the assumption that the edge is free. It is not: the captured readout cluster
runs to x=1300, so the chip painted over the end of the zoom readout, and the
Tracking labels wider than the pinned box ("GPU used") wrapped onto a second
line and grew out of the header.

The overlap began when the Tracking GPU opt-in widened the chip from 52 to 76
(commit ec3de02). Up to then the chip's left edge (1256) sat 1 px past the
zoom readout's reserved box (1255), which is what the readout's 84 px reserve
was sized against. Widening the chip moved its left edge to 1232, 23 px into the
reserve, and the longer "GPU used" label wrapped.

The layout this leaves, in design pixels (the editor is authored at 1320 wide):

    ... PEAK | 32 BANDS . 1.00x ZOOM         [chip]
             ^8                       ^8 clear ^ right: 12

* The chip is 52 wide in Mixing ("CPU"/"GPU") and 84 wide in Tracking, enough
  for "GPU used" on one line, and never wraps. Its left edge is at 1224 in
  Tracking and 1256 in Mixing.
* The zoom readout reserves 78 px (was 84, `patch_materialized_zoom_readout.py`),
  the width of "100.00x ZOOM" (12 glyphs at 6.5), so a long value still does not
  move its neighbours; the reserved box, not just today's text, ends 8 px
  before the chip.
* Room for that comes from the readouts moving left: the divider 26 px (it now
  sits 8.8 px right of the PEAK box, which does not move), the readout cluster
  27 px, and the two gaps around the separator dot shrinking from 6 to 3.
* The capture left two placeholder nodes after the zoom readout (a separator
  and the blank RES slot, both `aria-hidden`, drawn as nothing). Their captured
  boxes reserved 52 px under the chip; they now sit inside the zoom readout's
  reserved box and take no room.

The native host positions captured header nodes from the layout bindings that
`runtime.js` carries (`capturedLayoutBindings`, one copy per captured state);
the runtime document carries the same bindings, so both are edited and kept
identical. Applied by exact substitution with every patch point asserted, and
idempotent: a second run reports "already applied".

Exit codes: 0 applied or already applied, 1 a patch point is missing, ambiguous
or in an unexpected state.
"""
from __future__ import annotations

import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MATERIALIZED = os.path.join(ROOT, "native-ui", "materialized")
PATH = os.path.join(MATERIALIZED, "materialized-document.runtime.json")
RUNTIME_JS = os.path.join(MATERIALIZED, "runtime.js")

ZOOM_RESERVE = 78.0

# (path below the header, left before, left after, width after or None)
# Paths are header children: ["div", k] for the header's own children and
# [("div", 5), ("span", k)] inside the readout cluster.
HEADER = [("div", 0), ("div", 1)]
CLUSTER = HEADER + [("div", 5)]
EDITS = [
    (HEADER + [("div", 2)], 839.46875, 813.46875, None),     # hidden divider
    (HEADER + [("div", 3)], 858.46875, 832.46875, None),     # view mode (hidden)
    (HEADER + [("div", 4)], 1052.46875, 1026.46875, None),   # divider before the readouts
    (CLUSTER, 1071.46875, 1044.46875, 171.53125),            # readout cluster
    (CLUSTER + [("span", 1)], 87.03125, 84.03125, None),     # separator dot
    (CLUSTER + [("span", 2)], 99.53125, 93.53125, None),     # zoom readout
    # The two aria-hidden placeholders paint nothing (opacity 0, font size 0).
    # They keep their captured widths, 6.5 and 45.5, and move to the zoom
    # readout's own left edge, so they sit inside its reserved box: they take
    # no room under the chip, and neither has a degenerate box, which the
    # collapsed-box acceptance sweep reports for any labelled node of zero
    # width. 171.53125 with width 0 is the state an earlier version of this
    # patch produced; it is accepted and migrated.
    (CLUSTER + [("span", 3)], (170.53125, 171.53125), 93.53125, 6.5),    # placeholder dot
    (CLUSTER + [("span", 4)], (183.03125, 171.53125), 93.53125, 45.5),   # placeholder RES slot
]
# The cluster's width follows the placeholders, so its own "before" width is
# recorded once.
CLUSTER_WIDTH_BEFORE = 228.53125

HTML_EDITS = [
    # The chip: 84 wide in Tracking, never wrapping, with tighter side padding.
    ('right: 12, top: 9.5, width: mixing ? 52 : 76, boxSizing: "border-box", '
     'display: "inline-flex", alignItems: "center", justifyContent: "center", gap: 6,\n'
     '      padding: "3px 8px", borderRadius: 3,',
     'right: 12, top: 9.5, width: mixing ? 52 : 84, whiteSpace: "nowrap", '
     'boxSizing: "border-box", display: "inline-flex", alignItems: "center", '
     'justifyContent: "center", gap: 6,\n'
     '      padding: "3px 6px", borderRadius: 3,'),
    # The zoom readout's reserved width.
    ('minWidth: 84, marginRight: 64, fontFamily:', 'minWidth: 78, marginRight: 64, fontFamily:'),
]


def number(value):
    text = repr(round(float(value), 5))
    return text[:-2] if text.endswith(".0") else text


def path_of(entry):
    return [(step["tag"], step["index"]) for step in entry["path"]]


def _befores(before):
    return before if isinstance(before, tuple) else (before,)


def box_of(bindings, path):
    hits = [entry for entry in bindings if path_of(entry) == path]
    if len(hits) != 1:
        raise ValueError(f"layout binding {path} occurs {len(hits)} times")
    return hits[0]["box"]


def apply_document(document):
    """Edit the runtime document's own copy of the layout and the chip markup."""
    changed = False
    bindings = document["layout_bindings"]
    for path, before, after, width in EDITS:
        box = box_of(bindings, path)
        if any(abs(box["left"] - old) < 1e-6 for old in _befores(before)):
            box["left"] = after
            if width is not None:
                box["width"] = width
            changed = True
        elif abs(box["left"] - after) < 1e-6:
            if width is not None and abs(box["width"] - width) > 1e-6:
                raise ValueError(f"{path} is at its new left but not its new width")
        else:
            raise ValueError(f"{path} is at {box['left']}, expected {before} or {after}")
    html = document["html"]
    for old, new in HTML_EDITS:
        if old in html:
            if html.count(old) != 1:
                raise ValueError(f"patch point occurs {html.count(old)} times: {old[:60]!r}")
            html = html.replace(old, new)
            changed = True
        elif new not in html:
            raise ValueError(f"patch point is missing: {old[:60]!r}")
    document["html"] = html
    return changed


TAGS = ", ".join('{ "tag": "%s", "index": %d }' % step for step in HEADER)


def _pattern(path, left):
    tail = "".join(', { "tag": "%s", "index": %d }' % step for step in path[len(HEADER):])
    return re.compile(
        re.escape(TAGS + tail + '], "box": { "left": ' + number(left) + ', "top": ')
        + r'([0-9.]+), "width": ([0-9.]+), "height": ([0-9.]+) \}')


def apply_runtime_js(source):
    """Move the same bindings in every captured state's copy of the layout."""
    changed = False
    copies = None
    for path, before, after, width in EDITS:
        olds = [_pattern(path, left) for left in _befores(before)]
        new = _pattern(path, after)
        found_olds = [len(pattern.findall(source)) for pattern in olds]
        new_boxes = new.findall(source)
        found_old, found_new = sum(found_olds), len(new_boxes)
        if found_old and found_new:
            raise ValueError(f"{path}: some copies moved and some did not")
        if not found_old and not found_new:
            raise ValueError(f"{path}: no layout binding found in runtime.js")
        if width is not None and any(float(box_width) != width for _, box_width, _ in new_boxes):
            raise ValueError(f"{path}: patched runtime binding has an unexpected width")
        count = found_old or found_new
        if copies is None:
            copies = count
        elif count != copies:
            raise ValueError(f"{path}: {count} copies, expected {copies}")
        if found_old:
            def swap(match, left=after, new_width=width):
                text = match.group(0)
                head = text[:text.index('"left": ')]
                w = match.group(2) if new_width is None else number(new_width)
                return (head + '"left": ' + number(left) + ', "top": ' + match.group(1)
                        + ', "width": ' + w + ', "height": ' + match.group(3) + ' }')
            for pattern in olds:
                source = pattern.sub(swap, source)
            changed = True
    return source, changed


def main(document_path=PATH, runtime_path=RUNTIME_JS):
    with open(document_path, encoding="utf-8") as handle:
        document = json.load(handle)
    with open(runtime_path, encoding="utf-8", newline="") as handle:
        script = handle.read()
    try:
        changed = apply_document(document)
        script, script_changed = apply_runtime_js(script)
    except ValueError as error:
        print(str(error), file=sys.stderr)
        return 1
    if not changed and not script_changed:
        print("already applied  the header chip has its own slot")
        return 0
    if changed:
        with open(document_path, "w", encoding="utf-8") as handle:
            json.dump(document, handle, ensure_ascii=False, separators=(",", ":"))
    if script_changed:
        with open(runtime_path, "w", encoding="utf-8", newline="") as handle:
            handle.write(script)
    print("applied  the header chip has its own slot")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
