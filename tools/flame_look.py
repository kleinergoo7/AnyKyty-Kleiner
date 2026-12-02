from dataclasses import dataclass
from typing import Optional
from xml.sax.saxutils import escape, quoteattr

BACKGROUND = "#0d0e12"
PANEL = "#18181f"
EDGE = "#27272f"
LINE = "#3f3f46"
INK = "#f4f4f5"
MUTED = "#a1a1aa"
DIM = "#71717a"
DARK = "#0d0e12"
ROOT_FILL = EDGE

CATEGORIES = (
    ("game", "game threads", "#c084fc", "the title's own threads, and any thread Kyty does not name"),
    ("cp", "command processor", "#818cf8", "Kyty command processor: the thread that runs the guest command buffers"),
    ("execute", "execute", "#38bdf8", "Kyty execute: draws, dispatches and callbacks"),
    ("resolve", "resolve", "#2dd4bf", "Kyty resolve"),
    ("record", "record", "#4ade80", "Kyty record: replays the recorded commands into Vulkan"),
    ("submit", "submit", "#a3e635", "Kyty submit: hands command buffers to the GPU queue"),
    ("mirror", "mirror", "#f472b6", "Kyty guest memory mirror"),
    ("wait", "GPU waits, labels, readbacks", "#fbbf24", "waiting on the GPU, a label or a readback"),
    ("compile", "compiles", "#ef4444", "shader translation or pipeline compile: the stutter to hunt"),
    ("idle", "idle, other", "#3f3f46", "idle or unclassified: not a cost"),
)
COLORS = {key: color for key, _, color, _ in CATEGORIES}
COLORS["all"] = ROOT_FILL
ABOUT = {key: about for key, _, _, about in CATEGORIES}
ABOUT["all"] = "every thread kind; threads run in parallel, so the rows add up to more than the frame"
QUIET = ("idle",)

ROOT_CATEGORY = {"other": "game", "guest": "cp", "execute": "execute", "resolve": "resolve", "record": "record",
                 "submit_ahead": "submit", "mirror": "mirror", "compile": "compile"}
STAGE_CATEGORY = {
    "idle": "idle", "other": "idle", "compile_wait": "compile",
    "wait_gpu": "wait", "wait_ops": "wait", "wait_copies": "wait", "wait_mirror": "wait", "wait_label": "wait",
    "wait_flip": "wait", "readback": "wait", "label": "wait",
    "submit": "submit", "vk_submit": "submit", "queue_lock": "submit",
    "resolve": "resolve", "parse": "resolve", "replay": "record", "mirror": "mirror",
}

ROOT_NAME = "all threads"
WIDTH = 1200
PAD = 12
ROW = 20
BOX = 18
TEXT_X = 5
TEXT_Y = 13
MIN_WIDTH = 0.5
HINT = "Click a box to zoom · Esc resets · / searches"
SEPARATOR = " · "
ELLIPSIS = "…"
FONT = "Inter,'Segoe UI','Helvetica Neue',Arial,'Noto Sans','DejaVu Sans',sans-serif"

NARROW = set("fijlrtI.,:;'|!()[]/ ·›-")
WIDE = set("mwMW%@…<>+×")
UPPER = set("ABCDEFGHJKLNOPQRSTUVXYZ")


def estimate(text, size=12):
    total = 0.0
    for char in text:
        if char in NARROW:
            total += 0.47
        elif char in WIDE:
            total += 1.0
        elif char in UPPER:
            total += 0.8
        else:
            total += 0.66
    return total * size


def category(name, depth, parent):
    if depth == 0:
        return "all"
    if depth == 1:
        return ROOT_CATEGORY.get(name, "idle")
    return STAGE_CATEGORY.get(name, parent)


def ms_text(value):
    if value >= 100:
        return f"{value:.0f}"
    if value >= 10:
        return f"{value:.1f}"
    return f"{value:.2f}"


class Node:
    __slots__ = ("name", "value", "children", "kids", "parent", "depth", "category")

    def __init__(self, name, parent=None):
        self.name = name
        self.value = 0
        self.children = {}
        self.kids = []
        self.parent = parent
        self.depth = 0 if parent is None else parent.depth + 1
        self.category = "all"


def ordered(children):
    busy = sorted((child for child in children if child.name != "idle"), key=lambda child: (-child.value, child.name))
    return busy + [child for child in children if child.name == "idle"]


def build(stacks):
    root = Node(ROOT_NAME)
    for path, value in stacks.items():
        if value <= 0:
            continue
        node = root
        node.value += value
        for part in path.split(";"):
            child = node.children.get(part)
            if child is None:
                child = node.children[part] = Node(part, node)
            child.value += value
            node = child

    def finish(node):
        node.category = category(node.name, node.depth, node.parent.category if node.parent else "all")
        node.kids = ordered(node.children.values())
        for child in node.kids:
            finish(child)
    finish(root)
    return root


def walk(node):
    yield node
    for child in node.kids:
        yield from walk(child)


def depth_of(root):
    return 1 + max((depth_of(child) for child in root.kids), default=0)


@dataclass
class Header:
    run: str
    frames: int
    open_frames: int
    wall_ms: float
    median_ms: Optional[float]
    p90_ms: Optional[float]
    seconds: float
    gpu_busy: Optional[float]

    @property
    def counted(self):
        return max(self.frames + self.open_frames, 1)

    @property
    def fps(self):
        return self.frames / self.seconds if self.seconds > 0 else None

    def stats(self):
        frames = f"{self.frames} frames"
        if self.open_frames:
            frames += f" (+{self.open_frames} not presented)"
        parts = [frames,
                 "median " + (f"{self.median_ms:.1f} ms" if self.median_ms is not None else "n/a"),
                 "p90 " + (f"{self.p90_ms:.1f} ms" if self.p90_ms is not None else "n/a"),
                 (f"{self.fps:.1f} fps" if self.fps is not None else "n/a fps"),
                 f"run {self.seconds:.1f} s",
                 "GPU busy " + (f"{100 * self.gpu_busy:.1f} %" if self.gpu_busy is not None else "n/a")]
        return SEPARATOR.join(parts)


def numbers(value_us, header):
    ms = value_us / 1000
    share = 100 * ms / header.wall_ms if header.wall_ms > 0 else 0.0
    return ms_text(ms / header.counted), f"{share:.1f}", f"{ms:.1f}"


def tiers(name, per_frame, share, root=False):
    if root:
        return [f"{name}{SEPARATOR}{per_frame} ms/frame", name]
    out = [f"{name}{SEPARATOR}{per_frame} ms/frame{SEPARATOR}{share} %", f"{name}{SEPARATOR}{per_frame} ms/frame", name]
    words = name.split("_")
    for count in range(len(words) - 1, 0, -1):
        out.append("_".join(words[:count]) + ELLIPSIS)
    return out


def fit(options, room, measure=estimate):
    for option in options:
        if measure(option) <= room:
            return option
    return ""


def legend_rows(width=WIDTH, measure=estimate, size=12):
    rows = [[]]
    x = PAD
    for key, label, color, about in CATEGORIES:
        advance = 16 + measure(label, size) + 16
        if rows[-1] and x + advance - 16 > width - PAD:
            rows.append([])
            x = PAD
        rows[-1].append((x, key, label, color, about))
        x += advance
    return rows


def layout(root, width=WIDTH):
    places = {}

    def spread(node, x, w):
        places[id(node)] = (x, w)
        if node.value <= 0:
            return
        offset = x
        for child in node.kids:
            child_width = w * child.value / node.value
            spread(child, offset, child_width)
            offset += child_width
    spread(root, PAD, width - 2 * PAD)
    return places


CSS = ("text{font-family:" + FONT + ";font-size:12px;fill:#f4f4f5}"
       ".title{font-size:18px;font-weight:600}"
       ".stats{font-size:13px;fill:#a1a1aa}"
       ".key text,#status{fill:#a1a1aa}"
       ".n{cursor:pointer}"
       ".n text{fill:#0d0e12;pointer-events:none}"
       ".n.q text{fill:#a1a1aa}"
       ".n.r text{fill:#f4f4f5}"
       ".n.dim{opacity:.28}"
       ".n.hit rect{stroke:#f4f4f5;stroke-width:2}"
       ".btn{cursor:pointer}"
       ".btn rect{fill:#18181f;stroke:#3f3f46}"
       ".btn:hover rect{stroke:#818cf8}"
       ".btn text{pointer-events:none}"
       "#tip rect{fill:#18181f;stroke:#3f3f46}"
       "#tip .b{font-weight:600}"
       "#tip .m{fill:#a1a1aa}")

INPUT_STYLE = ("width:240px;height:26px;box-sizing:border-box;background:#18181f;color:#f4f4f5;"
               "border:1px solid #3f3f46;border-radius:6px;padding:0 8px;"
               "font:13px Inter,'Segoe UI',Arial,sans-serif;outline:none")

SCRIPT = r"""(function () {
var svg = document.documentElement;
var NS = 'http://www.w3.org/2000/svg';
var frames = Number(svg.getAttribute('data-frames')) || 1;
var wall = Number(svg.getAttribute('data-wall-ms')) || 0;
var pad = Number(svg.getAttribute('data-pad')) || 0;
var width = Number(svg.getAttribute('width'));
var height = Number(svg.getAttribute('height'));
var list = [], byId = {}, root = null, focus = null, hide = false, query = null;
var groups = svg.querySelectorAll('g.n');
var i, n;
for (i = 0; i < groups.length; i++) {
  var g = groups[i];
  n = {g: g, r: g.getElementsByTagName('rect')[0], t: g.getElementsByTagName('text')[0],
    name: g.getAttribute('data-n'), v: Number(g.getAttribute('data-v')), c: g.getAttribute('data-c'),
    ms: g.getAttribute('data-ms'), pct: g.getAttribute('data-pct'), tot: g.getAttribute('data-tot'),
    kids: [], parent: null, idle: 0, hit: false, x: 0, w: 0, on: false};
  byId[g.id] = n;
  list.push(n);
  var p = g.getAttribute('data-p');
  if (p && byId[p]) { n.parent = byId[p]; n.parent.kids.push(n); } else if (!root) { root = n; }
}
if (!root) return;
focus = root;
for (i = list.length - 1; i >= 0; i--) {
  n = list[i];
  if (n.name === 'idle' && n !== root) n.idle = n.v;
  if (n.parent) n.parent.idle += n.idle;
}
var about = {};
var keys = svg.querySelectorAll('g.key');
for (i = 0; i < keys.length; i++) about[keys[i].getAttribute('data-c')] = keys[i].getAttribute('data-d');
about.all = svg.getAttribute('data-all');
function legend() {
  var rows = {};
  for (var k = 0; k < keys.length; k++) {
    var chip = keys[k].getElementsByTagName('rect')[0], label = keys[k].getElementsByTagName('text')[0];
    var y = chip.getAttribute('y'), x = y in rows ? rows[y] : pad;
    chip.setAttribute('x', x.toFixed(1));
    label.setAttribute('x', (x + 16).toFixed(1));
    rows[y] = x + 16 + label.getComputedTextLength() + 18;
  }
}
var probe = document.createElementNS(NS, 'text');
probe.setAttribute('x', '-9999');
probe.setAttribute('y', '-9999');
svg.appendChild(probe);
var sizes = {};
function textWidth(s) {
  var w = 0;
  for (var k = 0; k < s.length; k++) {
    var c = s.charAt(k);
    if (!(c in sizes)) {
      probe.textContent = 'x' + c + 'x';
      var both = probe.getComputedTextLength();
      probe.textContent = 'xx';
      sizes[c] = both - probe.getComputedTextLength();
    }
    w += sizes[c];
  }
  return w;
}
function msText(v) { return v >= 100 ? v.toFixed(0) : v >= 10 ? v.toFixed(1) : v.toFixed(2); }
function value(m) { return hide ? m.v - m.idle : m.v; }
function numbers(m) {
  if (!hide || m.idle === 0) return [m.ms, m.pct, m.tot];
  var v = value(m);
  return [msText(v / 1000 / frames), (wall > 0 ? 100 * v / 1000 / wall : 0).toFixed(1), (v / 1000).toFixed(1)];
}
function tiers(m) {
  var f = numbers(m), out = [];
  if (m === root) return [m.name + ' · ' + f[0] + ' ms/frame', m.name];
  out.push(m.name + ' · ' + f[0] + ' ms/frame · ' + f[1] + ' %');
  out.push(m.name + ' · ' + f[0] + ' ms/frame');
  out.push(m.name);
  var words = m.name.split('_');
  for (var k = words.length - 1; k >= 1; k--) out.push(words.slice(0, k).join('_') + '…');
  return out;
}
function fit(m, room) {
  var options = tiers(m);
  for (var k = 0; k < options.length; k++) if (textWidth(options[k]) <= room) return options[k];
  return '';
}
function spread(m) {
  var total = value(m);
  if (total <= 0) return;
  var x = m.x;
  for (var k = 0; k < m.kids.length; k++) {
    var c = m.kids[k], v = value(c);
    if (v <= 0) continue;
    c.x = x;
    c.w = m.w * v / total;
    c.on = true;
    x += c.w;
    spread(c);
  }
}
function paint(m) {
  if (!m.on || m.w < 0.5) { m.g.setAttribute('display', 'none'); return; }
  m.g.removeAttribute('display');
  var gap = m.w > 3 ? 1 : 0;
  m.r.setAttribute('x', m.x.toFixed(2));
  m.r.setAttribute('width', (m.w - gap).toFixed(2));
  m.t.setAttribute('x', (m.x + 5).toFixed(2));
  m.t.textContent = fit(m, m.w - 10);
}
function layout() {
  var k, a;
  for (k = 0; k < list.length; k++) list[k].on = false;
  for (a = focus; a; a = a.parent) { a.x = pad; a.w = width - 2 * pad; a.on = true; }
  spread(focus);
  for (k = 0; k < list.length; k++) paint(list[k]);
}
function path(m) {
  var parts = [];
  for (var a = m; a && a !== root; a = a.parent) parts.unshift(a.name);
  return parts.length ? parts.join(' › ') : root.name;
}
var box = document.getElementById('q');
var status = document.getElementById('status');
var hint = status ? status.textContent : '';
function pattern(q) {
  try { return new RegExp(q, 'i'); } catch (e) { return new RegExp(q.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'), 'i'); }
}
function search() {
  var q = box ? box.value.replace(/^\s+|\s+$/g, '') : '';
  query = q ? pattern(q) : null;
  var count = 0, sum = 0, k;
  for (k = 0; k < list.length; k++) {
    n = list[k];
    n.hit = !!query && n !== root && value(n) > 0 && query.test(n.name);
    if (n.hit) count++;
    n.g.classList.toggle('hit', n.hit);
    n.g.classList.toggle('dim', !!query && !n.hit);
  }
  (function top(m, under) {
    if (m.hit && !under) sum += value(m);
    for (var j = 0; j < m.kids.length; j++) top(m.kids[j], under || m.hit);
  })(root, false);
  if (!status) return;
  if (query) {
    status.textContent = count ? count + (count > 1 ? ' boxes match' : ' box matches') + ' · ' + msText(sum / 1000 / frames) +
      ' ms/frame · ' + (wall > 0 ? 100 * sum / 1000 / wall : 0).toFixed(1) + ' % of the frame' : 'no match';
  } else if (focus !== root) {
    status.textContent = 'zoomed on ' + path(focus) + ' · click the bottom row or Esc to reset';
  } else {
    status.textContent = hint;
  }
}
var tip = document.getElementById('tip');
var tipBox = tip.getElementsByTagName('rect')[0];
var tipLines = tip.getElementsByTagName('text');
function point(evt) {
  var m = svg.getScreenCTM(), pt = svg.createSVGPoint();
  pt.x = evt.clientX;
  pt.y = evt.clientY;
  return m ? pt.matrixTransform(m.inverse()) : pt;
}
function show(m, evt) {
  var f = numbers(m);
  var lines = [path(m),
    m === root ? f[0] + ' ms/frame, summed over threads that run in parallel' : f[0] + ' ms/frame · ' + f[1] + ' % of the frame',
    'run total ' + f[2] + ' ms over ' + frames + ' frames' + (hide && m.idle ? ', idle hidden' : ''),
    about[m.c] || ''];
  tip.setAttribute('visibility', 'visible');
  var widest = 0;
  for (var k = 0; k < tipLines.length; k++) {
    tipLines[k].textContent = lines[k] || '';
    widest = Math.max(widest, tipLines[k].getComputedTextLength());
  }
  var w = widest + 20, h = 18 * tipLines.length + 12;
  tipBox.setAttribute('width', w.toFixed(1));
  tipBox.setAttribute('height', h);
  var pt = point(evt), x = pt.x + 14, y = pt.y + 18;
  if (x + w > width - 4) x = Math.max(4, pt.x - w - 10);
  if (y + h > height - 4) y = Math.max(4, pt.y - h - 10);
  tip.setAttribute('transform', 'translate(' + x.toFixed(1) + ',' + y.toFixed(1) + ')');
}
function hideTip() { tip.setAttribute('visibility', 'hidden'); }
function owner(target) {
  while (target && target !== svg) {
    if (target.classList && target.classList.contains('n')) return target;
    target = target.parentNode;
  }
  return null;
}
function zoom(m) {
  focus = m && value(m) > 0 ? m : root;
  layout();
  search();
}
var flame = document.getElementById('flame');
flame.addEventListener('mousemove', function (evt) {
  var g = owner(evt.target);
  if (g) show(byId[g.id], evt); else hideTip();
});
flame.addEventListener('mouseleave', hideTip);
flame.addEventListener('click', function (evt) {
  var g = owner(evt.target);
  if (g) { hideTip(); zoom(byId[g.id]); }
});
function on(id, fn) { var el = document.getElementById(id); if (el) el.addEventListener('click', fn); }
on('reset', function () { zoom(root); });
on('idle', function () {
  hide = !hide;
  var label = document.getElementById('idle').getElementsByTagName('text')[0];
  label.textContent = hide ? 'Show idle' : 'Hide idle';
  zoom(focus);
});
document.addEventListener('keydown', function (evt) {
  if (evt.key === 'Escape') {
    if (box) { box.value = ''; box.blur(); }
    zoom(root);
  } else if (evt.key === '/' && box && evt.target !== box) {
    evt.preventDefault();
    box.focus();
  }
});
if (box) box.addEventListener('input', search);
function fitWidth() {
  var w = Math.max(640, Math.floor(window.innerWidth || width));
  if (w === width) return;
  width = w;
  svg.setAttribute('width', w);
  svg.setAttribute('viewBox', '0 0 ' + w + ' ' + height);
  layout();
  search();
}
window.addEventListener('resize', fitWidth);
legend();
layout();
search();
fitWidth();
})();
"""


def svg(stacks, header, width=WIDTH):
    root = build(stacks)
    depth = depth_of(root)
    rows = legend_rows(width)
    legend_top = 66
    controls_top = legend_top + 18 * (len(rows) - 1) + 24
    flame_top = controls_top + 26 + 14
    height = flame_top + depth * ROW + PAD
    total = max(root.value, 0)
    parts = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}" '
        f'data-frames="{header.counted}" data-wall-ms="{header.wall_ms:.3f}" data-pad="{PAD}" '
        f'data-all={quoteattr(ABOUT["all"])}>',
        f"<style>{CSS}</style>",
        f'<rect id="bg" width="100%" height="100%" fill="{BACKGROUND}"/>',
        f'<text class="title" x="{PAD}" y="30">{escape(header.run)}</text>',
        f'<text class="stats" x="{PAD}" y="52">{escape(header.stats())}</text>',
        '<g id="legend">',
    ]
    for index, row in enumerate(rows):
        y = legend_top + 18 * index
        for x, key, label, color, about in row:
            parts.append(f'<g class="key" data-c="{key}" data-d={quoteattr(about)}>'
                         f'<rect x="{x:.1f}" y="{y}" width="10" height="10" rx="2" fill="{color}"/>'
                         f'<text x="{x + 16:.1f}" y="{y + 9}">{escape(label)}</text></g>')
    parts.append("</g>")
    idle_x = PAD + 252
    reset_x = idle_x + 92
    parts += [
        f'<foreignObject x="{PAD}" y="{controls_top}" width="240" height="26">'
        f'<input xmlns="http://www.w3.org/1999/xhtml" id="q" type="search" placeholder="Search stages (regex)" '
        f'autocomplete="off" spellcheck="false" style="{INPUT_STYLE}"/></foreignObject>',
        f'<g class="btn" id="idle"><rect x="{idle_x}" y="{controls_top}" width="84" height="26" rx="6"/>'
        f'<text x="{idle_x + 12}" y="{controls_top + 17}">Hide idle</text></g>',
        f'<g class="btn" id="reset"><rect x="{reset_x}" y="{controls_top}" width="92" height="26" rx="6"/>'
        f'<text x="{reset_x + 12}" y="{controls_top + 17}">Reset zoom</text></g>',
        f'<text id="status" x="{reset_x + 104}" y="{controls_top + 17}">{escape(HINT)}</text>',
        '<g id="flame">',
    ]
    places = layout(root, width)
    ids = {}
    for index, node in enumerate(walk(root)):
        ids[id(node)] = f"n{index}"
        x, w = places[id(node)]
        y = flame_top + (depth - 1 - node.depth) * ROW
        per_frame, share, run_total = numbers(node.value, header)
        is_root = node.parent is None
        classes = "n r" if is_root else ("n q" if node.category in QUIET else "n")
        hidden = ' display="none"' if w < MIN_WIDTH else ""
        gap = 1 if w > 3 else 0
        label = "" if w < MIN_WIDTH else fit(tiers(node.name, per_frame, share, is_root), w - 2 * TEXT_X)
        parent = f' data-p="{ids[id(node.parent)]}"' if node.parent is not None else ""
        parts.append(f'<g class="{classes}" id="{ids[id(node)]}"{parent} data-n={quoteattr(node.name)} '
                     f'data-c="{node.category}" data-v="{node.value}" data-ms="{per_frame}" data-pct="{share}" '
                     f'data-tot="{run_total}"{hidden}>'
                     f'<rect x="{x:.2f}" y="{y}" width="{w - gap:.2f}" height="{BOX}" rx="2" '
                     f'fill="{COLORS[node.category]}"/>'
                     f'<text x="{x + TEXT_X:.2f}" y="{y + TEXT_Y}">{escape(label)}</text></g>')
    parts += [
        "</g>",
        '<g id="tip" visibility="hidden" pointer-events="none"><rect width="10" height="10" rx="6"/>'
        '<text class="b" x="10" y="20"></text><text x="10" y="38"></text><text x="10" y="56"></text>'
        '<text class="m" x="10" y="74"></text></g>',
        f"<script><![CDATA[\n{SCRIPT}]]></script>",
        "</svg>",
    ]
    return "\n".join(parts) + "\n"
