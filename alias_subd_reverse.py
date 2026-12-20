"""Subd Reverse for Autodesk Alias 2027.1 and later.

Recover a polygon control cage from selected, untrimmed Alias NURBS face
surfaces. Boundaries remain rational curves throughout recovery.
Run this file in Alias' Python environment; it intentionally has no external
package dependencies.
"""

from __future__ import annotations

import base64
import json
import math
import os
import re
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict, deque
from contextlib import contextmanager
from functools import lru_cache
from pathlib import Path

_SHARED_INSTALL_FOLDER = "SubDReverse"
_SCRIPTS_SEARCH_PATH = r"%AppData%\Autodesk\Alias\SubDReverse"
_SEARCH_PATH_WORKER_ARG = "--subd-reverse-register-path-after-exit"


def _alias_user_root():
    return (Path(os.environ["APPDATA"]) / "Autodesk" / "Alias").resolve()


def _alias_preferences_file_for_host(host):
    edition = host.parent.parent.name
    match = re.fullmatch(r"Alias[A-Za-z ]*(\d{4}\.\d+)(?:\.\d+)*", edition, re.IGNORECASE)
    if host.parent.name.lower() != "bin" or not match:
        raise ValueError(f"Could not determine the Alias preferences version from {host}")
    return _alias_user_root() / f"UserPrefs{match[1]}" / "AutoStudio" / "DefaultPrefs.json"


def _alias_preferences_file():
    import ctypes
    from ctypes import wintypes

    get_module_filename = ctypes.WinDLL("kernel32", use_last_error=True).GetModuleFileNameW
    get_module_filename.argtypes = (wintypes.HMODULE, wintypes.LPWSTR, wintypes.DWORD)
    get_module_filename.restype = wintypes.DWORD
    buffer = ctypes.create_unicode_buffer(32768)
    length = get_module_filename(None, buffer, len(buffer))
    if not 0 < length < len(buffer):
        raise OSError("Could not determine the running Alias executable")
    return _alias_preferences_file_for_host(Path(buffer.value))


def _read_plugin_search_path(config):
    original = config.read_bytes()
    data = json.loads(original)
    if not isinstance(data, dict) or data.get("__type__") != "alias.prefs":
        raise ValueError("Unexpected Alias preferences file")
    nodes = [data]
    symbols = []
    registrations = []
    while nodes:
        node = nodes.pop()
        if not isinstance(node, dict):
            raise ValueError("Unexpected Alias preferences node")
        if node.get("__name__") == "AliasPrefsSymbols":
            symbols.append(node)
        children = node.get("__children__", [])
        if not isinstance(children, list):
            raise ValueError("Unexpected Alias preferences children")
        if node.get("__name__") == "PluginMgrEditor":
            registrations.extend(child for child in children if isinstance(child, dict)
                                 and child.get("__name__") == "loadedPlugins")
        nodes.extend(children)
    current = symbols[0].get("PLUGIN_PATH") if len(symbols) == 1 else None
    if not isinstance(current, str):
        raise ValueError("Alias Plugin Search Path is missing or is not a string")
    return original, current, registrations


def _with_scripts_search_path(current):
    def key(entry):
        return os.path.normcase(os.path.normpath(os.path.expandvars(entry.strip().strip('"'))))

    target = key(_SCRIPTS_SEARCH_PATH)
    entries = current.split(";")
    for i, entry in enumerate(entries):
        if key(entry) == target:
            entries[i] = _SCRIPTS_SEARCH_PATH
            return ";".join(entries)
    return _SCRIPTS_SEARCH_PATH + (";" + current if current else "")


def _installed_script():
    return _alias_user_root() / _SHARED_INSTALL_FOLDER / "alias_subd_reverse.py"


def _copy_to_scripts(source, target):
    if source == target:
        return
    payload = source.read_bytes()
    previous = target.read_bytes() if target.exists() else None
    if previous is not None:
        if previous == payload:
            return
        if b'name="Subd Reverse"' not in previous:
            raise ValueError("Another script occupies the installation path")
    target.parent.mkdir(parents=True, exist_ok=True)
    pending = None
    try:
        with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as fp:
            pending = Path(fp.name)
            fp.write(payload)
        if previous is None:
            pending.rename(target)  # Windows refuses to replace a newly created file.
        elif target.read_bytes() == previous:
            os.replace(pending, target)
        else:
            raise OSError("The installed script changed during installation")
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)


def _redirect_registration(payload, registrations, source, target):
    if source == target or not target.is_file() or len(registrations) != 1:
        return payload
    entries = registrations[0]
    old = [key for key in entries if Path(key) == source]
    existing = [key for key in entries if Path(key) == target]
    if len(old) != 1 or entries[old[0]] != "loaded" or len(existing) > 1:
        return payload
    if existing and entries[existing[0]] != "loaded":
        return payload

    # Only modify a unique, flat loadedPlugins object matching the parsed node.
    pattern = rb'\{\s*"__name__"\s*:\s*"loadedPlugins"(?:[^"{}]|"(?:\\.|[^"\\])*")*\}'
    matches = list(re.finditer(pattern, payload))
    if len(matches) != 1 or json.loads(matches[0].group()) != entries:
        return payload
    block = matches[0]
    keys = [m for m in re.finditer(rb',\s*("(?:\\.|[^"\\])*")\s*:\s*"loaded"', block.group())
            if json.loads(m.group(1)) == old[0]]
    if len(keys) != 1:
        return payload
    start, end = keys[0].span(0 if existing else 1)
    replacement = b"" if existing else json.dumps(target.as_posix()).encode("ascii")
    return payload[:block.start() + start] + replacement + payload[block.start() + end:]


def _save_plugin_search_path(config, source):
    original, current, registrations = _read_plugin_search_path(config)
    updated = _with_scripts_search_path(current)
    payload = original
    if updated != current:
        matches = list(re.finditer(rb'"PLUGIN_PATH"\s*:\s*("(?:\\.|[^"\\])*")', original))
        if len(matches) != 1 or json.loads(matches[0].group(1)) != current:
            raise ValueError("Alias Plugin Search Path cannot be uniquely located")
        start, end = matches[0].span(1)
        payload = original[:start] + json.dumps(updated).encode("ascii") + original[end:]
    payload = _redirect_registration(payload, registrations, source, _installed_script())
    if payload == original:
        return
    pending = None
    try:
        with tempfile.NamedTemporaryFile(mode="wb", dir=config.parent,
                                         prefix=".DefaultPrefs.", suffix=".tmp", delete=False) as fp:
            pending = Path(fp.name)
            fp.write(payload)
        if config.read_bytes() != original:
            raise OSError("Alias preferences changed during the update")
        os.replace(pending, config)
        pending = None
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)


def _register_path_after_exit(pid, config, source):
    """Use an OS process handle so Alias can finish saving its preferences."""
    import ctypes
    from ctypes import wintypes

    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    api.OpenProcess.restype = wintypes.HANDLE
    api.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    api.WaitForSingleObject.restype = wintypes.DWORD
    api.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
    api.GetExitCodeProcess.restype = wintypes.BOOL
    api.CreateMutexW.argtypes = (ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR)
    api.CreateMutexW.restype = wintypes.HANDLE
    api.ReleaseMutex.argtypes = (wintypes.HANDLE,)
    api.ReleaseMutex.restype = wintypes.BOOL
    api.CloseHandle.argtypes = (wintypes.HANDLE,)
    api.CloseHandle.restype = wintypes.BOOL
    process = api.OpenProcess(0x00101000, False, pid)  # SYNCHRONIZE | QUERY_LIMITED_INFORMATION
    if not process:
        return
    try:
        exit_code = wintypes.DWORD()
        if (api.WaitForSingleObject(process, 0xFFFFFFFF) == 0
                and api.GetExitCodeProcess(process, ctypes.byref(exit_code))
                and exit_code.value == 0):
            mutex = api.CreateMutexW(None, False, r"Local\AliasSubdReversePreferences")
            if not mutex:
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                if api.WaitForSingleObject(mutex, 15000) not in (0, 0x80):
                    raise OSError("Timed out waiting for the Alias preferences writer")
                try:
                    _save_plugin_search_path(config, source)
                finally:
                    api.ReleaseMutex(mutex)
            finally:
                api.CloseHandle(mutex)
    finally:
        api.CloseHandle(process)


if __name__ == "__main__" and len(sys.argv) == 5 and sys.argv[1] == _SEARCH_PATH_WORKER_ARG:
    _register_path_after_exit(int(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4]))
    raise SystemExit


import alias_api
from alias_api import palette
from alias_api.decorators import (
    continuous_tool, tool_init, tool_cleanup, tool_post_cleanup, on_mouse_pressed,
    on_mouse_move, on_mouse_released, plugin, plugin_init, plugin_exit,
)
from alias_api.gui import (
    EditorMixin, go_button, MouseButton, Modifier,
    controls, checkbox, color_input, double_slider, action_button, next_button,
    editor,
)

PLUGIN_VERSION = "0.6.1"
SPLIT_SEAM_CM = 0.00004
WELD_SEAM_CM = 0.001
SOLVE_REGULARIZATION = 0.0025
_LAST_CREATED_NAMES = []
_LAST_RUN_CONTEXT = None


def _require(status, message):
    if status != alias_api.AlStatusCode.Success:
        raise RuntimeError(message + " (%s)" % status)


def _delete_if_valid(obj, message):
    if alias_api.al_is_valid(obj):
        _require(obj.delete_object(), message)


def _vadd(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def _vsub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _vmul(a, s):
    return (a[0] * s, a[1] * s, a[2] * s)


def _dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _length(a):
    return math.sqrt(max(0.0, _dot(a, a)))


def _distance(a, b):
    return _length(_vsub(a, b))


def _full_knots(points, knots, degree):
    knots = list(knots)
    expected = len(points) + degree + 1
    if len(knots) == expected - 2 and knots:
        knots = [knots[0], *knots, knots[-1]]
    if (len(knots) != expected or not 1 <= degree < len(points)
            or not all(map(math.isfinite, knots))
            or any(a > b for a, b in zip(knots, knots[1:]))
            or knots[degree] >= knots[len(points)]):
        raise ValueError("Invalid NURBS knot vector")
    if knots[0] != knots[degree] or knots[-1] != knots[len(points)]:
        raise ValueError("Only clamped NURBS patch boundaries are supported")
    return knots


def _xyz(p):
    return (p[0] / p[3], p[1] / p[3], p[2] / p[3])


def _weighted_cv(point):
    # AlSurfaceCV::worldPosition returns Cartesian XYZ plus a separate weight.
    x, y, z, w = map(float, (point.x, point.y, point.z, point.w))
    cv = (x * w, y * w, z * w, w)
    if w <= 0 or not all(map(math.isfinite, cv)):
        raise ValueError("Expected finite NURBS CVs with positive weights")
    return cv


def _bezier_spans(points, knots, degree):
    """Insert interior knots in homogeneous space, preserving the NURBS locus."""
    pts = list(map(tuple, points))
    k = _full_knots(pts, knots, degree)
    for u, multiplicity in Counter(k[degree+1:len(pts)]).items():
        if multiplicity > degree or u <= k[0] or u >= k[-1]:
            raise ValueError("Invalid NURBS boundary multiplicity")
        for s in range(multiplicity, degree):
            span = k.index(u) + s - 1
            insert = []
            for i in range(span-degree+1, span-s+1):
                t = (u-k[i]) / (k[i+degree]-k[i])
                insert.append(tuple((1-t)*a + t*b for a, b in zip(pts[i-1], pts[i])))
            pts[span-degree+1:span-s] = insert
            k.insert(span+1, u)
    return tuple(tuple(pts[i:i+degree+1]) for i in range(0, len(pts)-1, degree))


def _reverse(edge):
    return tuple(span[::-1] for span in reversed(edge))


def _contains_span_run(edge, part):
    reverse = _reverse(part)
    return any(edge[i:i+len(part)] in (part, reverse) for i in range(len(edge)-len(part)+1))


def _split_span(span, t):
    """Exact de Casteljau split of a rational Bezier span."""
    left, right = [span[0]], [span[-1]]
    while len(span) > 1:
        span = [tuple((1-t)*a + t*b for a, b in zip(p, q)) for p, q in zip(span, span[1:])]
        left.append(span[0])
        right.append(span[-1])
    return tuple(left), tuple(reversed(right))


@lru_cache(maxsize=64)
def _bernstein_weights(m, n):
    return tuple(tuple(math.comb(m, i)*math.comb(n, j)/math.comb(m+n, i+j)
                       for j in range(n+1)) for i in range(m+1))


def _bernstein_product(a, b):
    m, n = len(a)-1, len(b)-1
    out = [0.] * (m+n+1)
    for i, (x, row) in enumerate(zip(a, _bernstein_weights(m, n))):
        for j, (y, weight) in enumerate(zip(b, row)):
            out[i+j] += x*y*weight
    return out


class _CurveBudgetExceeded(ValueError):
    pass


class _CurveBudget:
    def __init__(self, progress, steps=65536, shared=None):
        self.progress, self.steps = progress, steps
        self.shared = shared
        self.exhausted = False

    def step(self, cost=1):
        if self.shared is not None:
            self.shared.step(cost)
        old = self.steps
        self.steps -= cost
        if self.steps < 0:
            self.exhausted = True
            if self.shared is not None:
                self.shared.exhausted = True
            raise _CurveBudgetExceeded("NURBS curve comparison exceeded its work budget")
        if old // 128 != self.steps // 128:
            self.progress()


def _stationary_roots(row, budget):
    # Bernstein sign variation bounds the number of roots on each interval.
    pending = [(row, 0., 1.)]
    while pending:
        budget.step(max(1, len(row)//8))
        row, lo, hi = pending.pop()
        signs = [v > 0 for v in row if v]
        if not signs or all(s == signs[0] for s in signs):
            continue
        mid = (lo+hi)*.5
        if hi-lo <= 2.e-14:
            yield mid
            continue
        opposite_ends = row[0] and row[-1] and (row[0] > 0) != (row[-1] > 0)
        if opposite_ends and sum(a != b for a, b in zip(signs, signs[1:])) == 1:
            # One sign change certifies one root. Bisect its value in the
            # original interval rather than allocating two new polygons.
            a, b = 0., 1.
            sign = row[0] > 0
            while (b-a)*(hi-lo) > 2.e-14:
                budget.step()
                t = (a+b)*.5
                value = _bernstein_value(row, t)
                if value == 0:
                    a = b = t
                    break
                if (value > 0) == sign:
                    a = t
                else:
                    b = t
            yield lo + (hi-lo)*(a+b)*.5
            continue
        left, right = [row[0]], [row[-1]]
        while len(row) > 1:
            row = [(a+b)*.5 for a, b in zip(row, row[1:])]
            left.append(row[0])
            right.append(row[-1])
        if not left[-1]:
            yield mid
        pending.extend(((left, lo, mid), (right[::-1], mid, hi)))


def _bernstein_value(row, t):
    # Horner evaluation in t/(1-t), mirrored to keep the ratio <= 1.
    if t > .5:
        row, t = row[::-1], 1.-t
    n = len(row)-1
    ratio = t/(1.-t)
    value = 0.
    for coefficient, weight in zip(reversed(row), _binomial_row(n)):
        value = value*ratio + coefficient*weight
    return value  # positive scaling by (1-t)**n does not affect the sign


@lru_cache(maxsize=64)
def _binomial_row(degree):
    return tuple(math.comb(degree, i) for i in range(degree+1))


def _span_data(span):
    points = tuple(map(_xyz, span))
    bounds = tuple((min(axis), max(axis)) for axis in zip(*points))
    w = tuple(p[3] for p in span)
    return points[0], points[-1], bounds, w, tuple(b-a for a, b in zip(w, w[1:]))


def _nearest(point, edge, budget, span_data=_span_data):
    # For C = X/W and D = X - point*W, interior minima satisfy
    # D dot (D' W - D W') = 0. Test every span endpoint as well.
    best = (math.inf, 0, 0.)
    for index, span in enumerate(edge):
        budget.step(len(span)**2)
        start, end, bounds, w, dw = span_data(span)
        if math.hypot(*(max(lo-p, 0., p-hi) for p, (lo, hi) in zip(point, bounds))) > best[0]:
            continue
        best = min(best, (math.dist(point, start), index, 0.), (math.dist(point, end), index, 1.))
        rational = any(dw)
        terms = []
        for k in range(3):
            d = [p[k]-point[k]*p[3] for p in span]
            tangent = [b-a for a, b in zip(d, d[1:])]
            if rational:
                tangent = [x-y for x, y in zip(_bernstein_product(tangent, w),
                                                _bernstein_product(d, dw))]
            terms.append(_bernstein_product(d, tangent))
        for t in _stationary_roots([sum(v) for v in zip(*terms)], budget):
            p = _split_span(span, t)[0][-1]
            best = min(best, (math.dist(point, _xyz(p)), index, t))
    return best


def _bounded_gap(a, b, limit):
    # Bound (Xa Wb - Xb Wa)/(Wa Wb) on the entire parameter interval.
    m, n = len(a)-1, len(b)-1
    if m == n and all(p[3] == q[3] for p, q in zip(a, b)):
        return all(math.dist(_xyz(p), _xyz(q)) <= limit for p, q in zip(a, b))
    for k in range(m+n+1):
        x = y = z = w = 0.
        for i in range(max(0, k-n), min(k, m)+1):
            p, q = a[i], b[k-i]
            c = math.comb(m, i)*math.comb(n, k-i)
            x += c*(p[0]*q[3]-q[0]*p[3])
            y += c*(p[1]*q[3]-q[1]*p[3])
            z += c*(p[2]*q[3]-q[2]*p[3])
            w += c*p[3]*q[3]
        if math.hypot(x, y, z) > limit*w:
            return False
    return True


def _split_edge_at(edge, index, t):
    if t == 0. and index > 0:
        return edge[:index], edge[index:]
    if t == 1. and index+1 < len(edge):
        return edge[:index+1], edge[index+1:]
    first, last = _split_span(edge[index], t)
    return edge[:index]+(first,), (last,)+edge[index+1:]


def _edges_agree(a, b, limit, budget, span_data):
    # Match knot breaks by projection. If parameter speeds differ, split
    # the original rational spans until each full interval is certified.
    pending = [(a, b, 0)]
    while pending:
        a, b, depth = pending.pop()
        budget.step(len(a) + len(b))
        if (math.dist(_xyz(a[0][0]), _xyz(b[0][0])) > limit or
                math.dist(_xyz(a[-1][-1]), _xyz(b[-1][-1])) > limit):
            return False
        if len(a) == len(b):
            for x, y in zip(a, b):
                budget.step(max(1, len(x)*len(y)//16))
                if not _bounded_gap(x, y, limit):
                    break
            else:
                continue
        if depth >= 40:
            raise _CurveBudgetExceeded("NURBS curve comparison exceeded its split depth")
        if len(b) > len(a):
            a, b = b, a
        if len(a) > 1:
            cut = len(a)//2
            first, last = a[:cut], a[cut:]
        else:
            l, r = _split_span(a[0], .5)
            first, last = (l,), (r,)
        gap, j, t = _nearest(_xyz(first[-1][-1]), b, budget, span_data)
        if gap > limit:
            return False
        left, right = _split_edge_at(b, j, t)
        pending.extend(((first, left, depth+1), (last, right, depth+1)))
    return True


class _Geometry:
    """Geometry and bounded curve queries owned by one preview or batch."""

    def __init__(self, curve_steps=8_000_000):
        self.surfaces = {}
        self.normals = {}
        self.matches = {}
        self._curve_work = _CurveBudget(lambda: None, steps=curve_steps)
        self.bounds = lru_cache(maxsize=4096)(_span_data)
        self.reversed = lru_cache(maxsize=2048)(_reverse)

    @property
    def budget_exhausted(self):
        return self._curve_work.exhausted

    def budget(self, progress, steps=65536):
        return _CurveBudget(progress, steps, shared=self._curve_work)

    def read(self, node, split_pair, progress):
        if node not in self.surfaces:
            self.surfaces[node] = _surface_data(node, split_pair, progress)
        return self.surfaces[node]

    def match(self, a, b, limit, progress):
        if a == b:
            return True
        key = (a, b, limit)
        for variant in (key, (b, a, limit)):
            if variant in self.matches:
                return self.matches[variant]
        ra, rb = self.reversed(a), self.reversed(b)
        for variant in ((ra, rb, limit), (rb, ra, limit)):
            if variant in self.matches:
                return self.matches[variant]
        try:
            matched = _edges_agree(a, b, limit, self.budget(progress), self.bounds)
        except _CurveBudgetExceeded:
            # A partial analysis must never certify a weld or a merge.
            self._curve_work.exhausted = True
            matched = False
        if len(self.matches) >= 4096:
            self.matches.clear()
        self.matches[key] = matched
        return matched

    def shared_edge(self, a, b, progress):
        return self.match(a, b, _local_seam_limit(a, b), progress)

    def nearest(self, point, edge, progress, budget=None):
        return _nearest(point, edge, budget or self.budget(progress), self.bounds)



def _read_world_cv(cv):
    result = cv.world_position()
    if not isinstance(result, (tuple, list)) or len(result) < 2:
        raise RuntimeError("Unsupported AlSurfaceCV.world_position() result")
    status, point = result[0], result[1]
    if status != alias_api.AlStatusCode.Success:
        raise RuntimeError("Alias could not read a NURBS CV in world space")
    return _weighted_cv(point)


def _cv_grid(node, progress):
    surface = node.surface()
    u_count = surface.u_number_of_cvs()
    v_count = surface.v_number_of_cvs()
    grid = [[None for _ in range(u_count)] for _ in range(v_count)]
    ordered = []
    invalid_indices = False
    for index, cv in enumerate(surface.iter_cvs_u()):
        if index % 128 == 0:
            progress()
        u, v = cv.u_index(), cv.v_index()
        value = _read_world_cv(cv)
        ordered.append(value)
        if (0 <= u < u_count and 0 <= v < v_count) and grid[v][u] is None:
            grid[v][u] = value
        else:
            invalid_indices = True
    if len(ordered) != u_count * v_count:
        raise RuntimeError("Alias returned an incomplete NURBS CV lattice")
    if invalid_indices:
        # Alias has returned duplicate index pairs for degree-one surfaces.
        # Recover only when both SDK traversal orders agree on the lattice.
        other = []
        for index, cv in enumerate(surface.iter_cvs_v()):
            if index % 128 == 0:
                progress()
            other.append(_read_world_cv(cv))
        if other != [ordered[v*u_count+u] for u in range(u_count) for v in range(v_count)]:
            raise ValueError("Alias returned inconsistent NURBS CV indices")
        grid = [ordered[v*u_count:(v+1)*u_count] for v in range(v_count)]
    return surface, tuple(map(tuple, grid))


def _surface_data(node, split_pair, progress):
    surface, grid = _cv_grid(node, progress)
    u_knots, v_knots = tuple(surface.real_u_knot_vector()), tuple(surface.real_v_knot_vector())
    u_degree, v_degree = surface.u_degree(), surface.v_degree()
    trimmed = bool(surface.trimmed())
    if trimmed:
        # Some split exports retain trim metadata on a full rectangular patch.
        # Only consider paired XShell siblings with a fully active sampled grid.
        def domain(knots, degree, count):
            full = _full_knots(range(count), knots, degree)
            return [full[degree] + (full[count] - full[degree]) * (0.000001 + 0.999998 * i / 32)
                    for i in range(33)]
        def rectangle_active():
            vs = domain(v_knots, v_degree, len(grid))
            for u in domain(u_knots, u_degree, len(grid[0])):
                progress()
                if not all(surface.is_point_active(u, v) for v in vs):
                    return False
            return True
        if not split_pair or not rectangle_active():
            raise ValueError("Unsupported trimmed patch: " + node.name)
    return grid, u_knots, v_knots, u_degree, v_degree, trimmed


def _surface_edges(data):
    grid, u_knots, v_knots, u_degree, v_degree, _ = data
    u_last, v_last = len(grid[0]) - 1, len(grid) - 1
    edge_cv_rows = [
        (grid[0], u_knots, u_degree, False),
        ([grid[v][u_last] for v in range(v_last + 1)], v_knots, v_degree, False),
        (grid[v_last], u_knots, u_degree, True),
        ([grid[v][0] for v in range(v_last + 1)], v_knots, v_degree, True),
    ]
    edges, handles = [], []
    for points, knots, degree, reverse in edge_cv_rows:
        edge = _bezier_spans(points, knots, degree)
        if reverse:
            edge = _reverse(edge)
        edges.append(edge)
        handles.append((_xyz(edge[0][1]), _xyz(edge[-1][-2])))
    corners = [_xyz(edge[0][0]) for edge in edges]
    return corners, edges, (u_last+1, v_last+1), handles


class _Progress:
    def __init__(self, bar=None):
        self.bar = bar
        self.value = 0

    def __call__(self, value=None):
        if self.bar is None:
            return
        if value is not None and int(value) > self.value:
            self.bar.increment(int(value) - self.value)
            self.value = int(value)
        if self.bar.cancelled:
            raise InterruptedError("Cancelled with Esc.")


def _selected_surface_nodes(progress):
    # Only descend from picked DAG roots. Never walk a selected root's siblings.
    pending = list(reversed(alias_api.get_pick_item_dag_nodes()))
    seen, nodes = set(), []
    while pending:
        progress()
        node = pending.pop()
        if node is None or node in seen:
            continue
        seen.add(node)
        if node.type() == alias_api.AlObjectType.SurfaceNodeType:
            nodes.append(node.as_surface_node_ptr())
        elif node.type() == alias_api.AlObjectType.GroupNodeType:
            group = node.as_group_node_ptr()
            if group.as_subdiv_ptr() is None:
                pending.extend(reversed(alias_api.get_children(group)))
    return nodes


def _split_key(node):
    name = node.name.casefold()
    if "_xshell" not in name:
        return None
    parent = node.parent_node()
    if parent is not None and parent.name.casefold().split("#")[0] in ("subdivface", "subdivpatch"):
        return parent, name.split("_xshell")[0]
    return None


def _join_split_pair(pair, tolerance, progress, geometry):
    # Two siblings from a split Alias face must share one reversed seam.
    a, b = pair
    matches = [(i, j) for i, x in enumerate(a["edges"]) for j, y in enumerate(b["edges"])
               if math.dist(_xyz(x[0][0]), _xyz(y[-1][-1])) <= tolerance
               and math.dist(_xyz(x[-1][-1]), _xyz(y[0][0])) <= tolerance]
    if len(matches) != 1:
        raise ValueError("Ambiguous split face seam: " + a["node"].name)
    i, j = matches[0]
    left = a["edges"][i:] + a["edges"][:i]
    right = b["edges"][j:] + b["edges"][:j]
    if not geometry.match(left[0], _reverse(right[0]), tolerance, progress):
        raise ValueError("Split face boundaries disagree: " + a["node"].name)
    edges = [left[1], left[2], left[3], right[1], right[2], right[3]]
    outer = [edges[1], edges[2] + edges[3], edges[4], edges[5] + edges[0]]
    ha, hb = a["handles"], b["handles"]
    handles = [ha[(i+2)%4], (ha[(i+3)%4][0], hb[(j+1)%4][1]),
               hb[(j+2)%4], (hb[(j+3)%4][0], ha[(i+1)%4][1])]
    return dict(a, corners=[_xyz(e[0][0]) for e in outer], edges=outer, handles=handles, parts=pair)


def _skip_record(skipped, record, reason):
    for part in _source_parts(record):
        skipped[part["node"]] = str(reason)


def _source_parts(record):
    pending = [record]
    while pending:
        part = pending.pop()
        if "parts" in part:
            pending.extend(reversed(part["parts"]))
        else:
            yield part


def _seam_normals(record, side, geometry):
    """Evaluate surface tangent planes on the shared NURBS boundary."""
    key = record["node"], side
    if key in geometry.normals:
        return geometry.normals[key]
    grid, uk, vk, ud, vd, _ = geometry.surfaces[record["node"]]
    if side in (0, 2):
        row = grid[1 if side == 0 else -2]
        knots, degree = uk, ud
    else:
        row = [r[-2 if side == 1 else 1] for r in grid]
        knots, degree = vk, vd
    inner = _bezier_spans(row, knots, degree)
    if side >= 2:
        inner = _reverse(inner)
    result = record["edges"][side], inner
    geometry.normals[key] = result
    return result


def _normal_at(boundary, inner, i, t):
    left, right = _split_span(boundary[i], t)
    tangent = _vsub(_xyz(right[1]), _xyz(right[0])) if t < .5 else _vsub(_xyz(left[-1]), _xyz(left[-2]))
    inward = _vsub(_xyz(_split_span(inner[i], t)[0][-1]), _xyz(left[-1]))
    x, y, z = tangent
    a, b, c = inward
    return (y*c-z*b, z*a-x*c, x*b-y*a)


def _smooth_seam(a, j, b, l, progress, geometry):
    # Test both knot partitions, even if the two sides have different speeds.
    first = _seam_normals(a, j, geometry)
    second = _seam_normals(b, l, geometry)
    budget = geometry.budget(progress)
    threshold = math.cos(math.radians(.5))
    # Most split patches share the same knot partition and speed. Use the
    # certified parameter correspondence directly on identical spans.
    direct = first[0] == geometry.reversed(second[0])
    if not direct and len(first[0]) == len(second[0]):
        for x, y in zip(first[0], geometry.reversed(second[0])):
            budget.step(max(1, len(x)*len(y)//16))
            if not _bounded_gap(x, y, 1.e-8):
                break
        else:
            direct = True
    for (edge, inner), (other, adjacent) in ((first, second), (second, first)):
        for i, span in enumerate(edge):
            progress()
            for t in (0., .25, .5, .75, 1.):
                budget.step(max(1, (len(span) + len(inner[i])) // 4))
                if direct:
                    gap, index, u = 0., len(other)-1-i, 1.-t
                else:
                    p = _xyz(_split_span(span, t)[0][-1])
                    gap, index, u = geometry.nearest(p, other, progress, budget)
                n = _normal_at(edge, inner, i, t)
                m = _normal_at(other, adjacent, index, u)
                if gap > WELD_SEAM_CM or _dot(n, m) <= threshold*_length(n)*_length(m):
                    return False
        if direct:
            break
    return True


class _SpatialIndex:
    def __init__(self, radius):
        self.radius = radius
        self.cells = defaultdict(list)

    def cell(self, point):
        return tuple(math.floor(c / self.radius) for c in point)

    def add(self, point, value):
        self.cells[self.cell(point)].append((point, value))

    def near(self, point):
        x, y, z = self.cell(point)
        for i in (x-1, x, x+1):
            for j in (y-1, y, y+1):
                for k in (z-1, z, z+1):
                    for other, value in self.cells.get((i, j, k), ()):
                        distance = math.dist(point, other)
                        if distance <= self.radius:
                            yield distance, value

    def unique(self, point):
        hits = {value for _, value in self.near(point)}
        return next(iter(hits)) if len(hits) == 1 else None


def _merge_redundant(records, progress, geometry):
    """Remove a split only with a matching full neighbor across a T junction."""
    # Match locally before welding. A sliver can otherwise shrink the weld
    # radius for the entire shell, including unrelated pole patches.
    radius = WELD_SEAM_CM
    index, sides = _SpatialIndex(radius), defaultdict(list)
    vertex_count = 0

    def vertex(p):
        nonlocal vertex_count
        near = {key for _, key in index.near(p)}
        if len(near) > 1:
            return None
        if near:
            return next(iter(near))
        key = vertex_count
        vertex_count += 1
        index.add(p, key)
        return key

    loops = []
    for i, record in enumerate(records):
        if i % 64 == 0:
            progress()
        loop = [vertex(p) for p in record["corners"]]
        loops.append(loop)
        if None in loop or len(set(loop)) != 4:
            continue
        for j, (a, b) in enumerate(zip(loop, loop[1:]+loop[:1])):
            sides[tuple(sorted((a, b)))].append((i, j))

    def join_end(i, j, k, l):
        # At the start of seam i:j, concatenate the two outside curves.
        x, z, y = loops[i][j-1], loops[i][j], loops[k][(l+2)%4]
        if x == y:
            return None
        a = records[i]["edges"][j-1]
        b = records[k]["edges"][(l+1)%4]
        endpoint_limit = _local_seam_limit(a, b)
        if math.dist(_xyz(a[-1][-1]), _xyz(b[0][0])) > endpoint_limit:
            return None
        t = _vsub(_xyz(a[-1][-1]), _xyz(a[-1][-2]))
        u = _vsub(_xyz(b[0][1]), _xyz(b[0][0]))
        if _dot(t, u) <= math.cos(math.radians(.1))*_length(t)*_length(u):
            return None
        left = sides[tuple(sorted((x, z)))]
        right = sides[tuple(sorted((z, y)))]
        across = sides.get(tuple(sorted((x, y))), ())
        if not across:
            if len(left) == len(right) == 1:
                return ()  # open rim
            if len(left) == len(right) == 2:
                neighbors = []
                for uses, own, curve, start in ((left, i, a, x), (right, k, b, z)):
                    h, side = next((h, side) for h, side in uses if h != own)
                    other = records[h]["edges"][side]
                    if loops[h][side] != start:
                        other = _reverse(other)
                    if not geometry.match(curve, other, radius, progress):
                        return None
                    neighbors.append(h)
                return tuple(sorted(neighbors))
            return None
        if len(across) != 1 or len(left) != 1 or len(right) != 1:
            return None
        h, o = across[0]
        edge = records[h]["edges"][o]
        if loops[h][o] != x:
            edge = _reverse(edge)
        return True if geometry.match(a+b, edge, radius, progress) else None

    candidates = {}
    for pair in sides.values():
        if len(pair) != 2:
            continue
        (i, j), (k, l) = pair
        a, b = records[i], records[k]
        if (a.get("parts") or b.get("parts") or "pole" in (a["kind"], b["kind"])
                or loops[i][j] != loops[k][(l+1)%4]
                or len(set(loops[i]+loops[k])) != 6):
            continue
        seam_limit = _local_seam_limit(a["edges"][j], b["edges"][l])
        # Test topology first. Tangency alone is common on normal SubD patches.
        if not any(tuple(sorted((loops[h][o-1], loops[g][(p+2)%4]))) in sides
                   for h, o, g, p in ((i, j, k, l), (k, l, i, j))):
            continue
        ends = (join_end(i, j, k, l), join_end(k, l, i, j))
        if None in ends or True not in ends:
            continue
        try:
            merged = _join_split_pair([a, b], seam_limit, progress, geometry)
            if not _smooth_seam(a, j, b, l, progress, geometry):
                continue
        except (ValueError, RuntimeError):
            continue
        merged["kind"] = b["kind"] if a["kind"] == "unnamed" else a["kind"]
        merged["redundant"] = True
        candidates[i, k] = merged, [e for e in ends if e and e is not True]

    # Ambiguous or unpaired continuations would create new T junctions.
    counts = Counter(i for key in candidates for i in key)
    valid = {key for key in candidates if all(counts[i] == 1 for i in key)}
    while True:
        rejected = {key for key in valid if any(other not in valid for other in candidates[key][1])}
        if not rejected:
            break
        valid -= rejected
    replace = {i: candidates[i, k][0] for i, k in valid}
    consumed = {k for i, k in valid}
    return [replace.get(i, r) for i, r in enumerate(records) if i not in consumed]


def _local_seam_limit(a, b):
    length = min(math.dist(_xyz(e[0][0]), _xyz(e[-1][-1])) for e in (a, b))
    return min(WELD_SEAM_CM, max(1.e-7, .01 * length))


def _merge_grids(records, progress, geometry, selected_seams=None):
    """Recognize split quad grids and one extra refinement of named pole fans."""
    sides, around = defaultdict(list), defaultdict(list)
    for i, r in enumerate(records):
        ids = r["ids"]
        for j, v in enumerate(ids):
            around[v].append(i)
            sides[tuple(sorted((v, ids[j-1])))].append((i, (j-1)%4))

    def users(x, y):
        return sides.get(tuple(sorted((x, y))), ())

    def opposite(i, v):
        loop = records[i]["ids"]
        return loop[(loop.index(v)+2)%4]

    def continuous(a, b):
        t = _vsub(_xyz(a[-1][-1]), _xyz(a[-1][-2]))
        u = _vsub(_xyz(b[0][1]), _xyz(b[0][0]))
        return _dot(t, u) > math.cos(math.radians(.1))*_length(t)*_length(u)

    checked = {}

    def smooth(pair):
        (i, j), (k, l) = pair
        key = i, j, k, l
        if key not in checked:
            a, b = records[i], records[k]
            checked[key] = (a["ids"][j] == b["ids"][(l+1)%4]
                            and geometry.match(a["edges"][j], _reverse(b["edges"][l]),
                                               WELD_SEAM_CM, progress)
                            and _smooth_seam(a, j, b, l, progress, geometry))
        return checked[key]

    def outline(group):
        # Trace a single oriented perimeter. Every removed seam must be G1
        # at the interior checks, including those between adjacent grids.
        rim, internal = {}, []
        for i in sorted(group):
            r = records[i]
            for j, x in enumerate(r["ids"]):
                y = r["ids"][(j+1)%4]
                pair = users(x, y)
                if len(pair) > 2:
                    return
                if len(pair) == 2 and all(k in group for k, _ in pair):
                    if i == pair[0][0]:
                        if selected_seams is not None and frozenset(pair) not in selected_seams:
                            return
                        internal.append(pair)
                elif x in rim:
                    return
                else:
                    rim[x] = y, r["edges"][j]
        if not rim or set(rim) != {y for y, _ in rim.values()}:
            return
        corners = {y for y, edge in rim.values() if not continuous(edge, rim[y][1])}
        if len(corners) != 4:
            return
        start = v = min(corners)
        ids, edges = [], []
        for step in range(len(rim)):
            if v in corners:
                ids.append(v)
                edges.append(())
            v, edge = rim[v]
            edges[-1] += edge
            if v == start and step+1 != len(rim):
                return
        if v != start or len(ids) != 4:
            return
        try:
            if not all(smooth(pair) for pair in internal):
                return
        except (ValueError, RuntimeError):
            return
        parts = [records[i] for i in sorted(group)]
        return dict(parts[0], ids=ids, corners=[_xyz(e[0][0]) for e in edges],
                    edges=edges, handles=[(_xyz(e[0][1]), _xyz(e[-1][-2])) for e in edges],
                    parts=parts, redundant=True)

    if selected_seams is not None:
        return outline(set(range(len(records))))

    def quad(v, kind):
        group = frozenset(around[v])
        if len({records[i]["partition"] for i in group}) != 1:
            return
        if len(group) != 4 or any(records[i]["kind"] != kind or records[i].get("parts")
                                  for i in group):
            return
        if len({x for i in group for x in records[i]["ids"]}) != 9:
            return
        if any(len(users(v, x)) != 2 for i in group for x in records[i]["ids"]
               if x != v and x != opposite(i, v)):
            return
        return group

    # A full edge opposite two shorter edges anchors the phase of the grid.
    seeds = set()
    for (a, b), pair in sides.items():
        if len(pair) != 1:
            continue
        h, o = pair[0]
        full = records[h]["edges"][o]
        x, y = records[h]["ids"][o], records[h]["ids"][(o+1)%4]
        for i in around[x]:
            if i == h:
                continue
            r = records[i]
            j = r["ids"].index(x)
            for step in (-1, 1):
                z = r["ids"][(j+step)%4]
                if len(users(x, z)) != 1 or len(users(z, y)) != 1:
                    continue
                k, l = users(z, y)[0]
                if len({records[g]["partition"] for g in (h, i, k)}) != 1:
                    continue
                if len({h, i, k}) != 3:
                    continue
                first = r["edges"][j] if step == 1 else _reverse(r["edges"][j-1])
                second = records[k]["edges"][l]
                if records[k]["ids"][l] != z:
                    second = _reverse(second)
                if continuous(first, second) and geometry.match(first+second, full, WELD_SEAM_CM, progress):
                    seeds.update(set(r["ids"]).intersection(records[k]["ids"])-{z})

    candidates = {}
    for v in sorted(seeds):
        group = quad(v, "ordinary")
        if group:
            out = outline(group)
            if out:
                candidates[group] = out

    # Follow the two opposite half-edges into an adjacent row. A crossing
    # proposal is provisional until all new exterior edges match neighbors.
    occupied = set().union(*candidates)
    for group, out in list(candidates.items()):
        extensions = []
        for x in out["ids"]:
            for i in group:
                if x not in records[i]["ids"]:
                    continue
                loop = records[i]["ids"]
                for step in (-1, 1):
                    z = loop[(loop.index(x)+step)%4]
                    more = quad(z, "ordinary")
                    if not more or len(more & group) != 2 or (more-group) & occupied:
                        continue
                    union = group | more
                    if union not in extensions:
                        extensions.append(union)
        for union in extensions:
            expanded = outline(union)
            if expanded:
                candidates[union] = expanded

    # Each original sector at a refined extraordinary point is itself a
    # 2x2 grid. Require the entire fan and disjoint sectors, never a subset.
    fans = []
    for hub, members in around.items():
        if len(members) < 5 or any(records[i]["kind"] != "pole" for i in members):
            continue
        groups = [quad(opposite(i, hub), "pole") for i in members]
        if len({records[i]["partition"] for i in members}) != 1:
            continue
        if not all(groups) or len(set().union(*groups)) != 4*len(groups):
            continue
        sectors = [outline(g) for g in groups]
        if any(not r or hub not in r["ids"] for r in sectors):
            continue
        faces = _fan_faces(sectors, geometry, progress)
        if len(faces) != 1 or faces[0]["kind"] != "pole_fan":
            continue
        fans.append((groups, sectors, _edge_constraints(faces)))

    if not candidates and not fans:
        return records
    # Validate whole proposed regions. A virtual boundary must match either
    # another proposed full boundary, a retained edge, or an actual open rim.
    options = []
    for group, r in candidates.items():
        options.append((group, [r], _edge_constraints([{"face": r["ids"], "source_records": [r]}])))
    for groups, sectors, edges in fans:
        options.append((frozenset().union(*groups), sectors, edges))

    def supported(active):
        offered = defaultdict(list)
        for i in active:
            for key, curve in options[i][2].items():
                offered[key].append((i, curve))
        keep = set()
        for i in active:
            group, _, edges = options[i]
            matched = 0
            partners = set()
            progress()
            for key, curve in edges.items():
                a, b = key
                others = [(k, other) for k, other in offered[key]
                          if group.isdisjoint(options[k][0])]
                existing = [(h, j) for h, j in users(a, b) if h not in group]
                if others or existing:
                    # Overlapping alternatives may offer the same boundary.
                    # They cannot both survive the ownership check below.
                    for k, _ in others:
                        partners.update(options[k][0])
                    if len(others) > 1 and all(not options[k][0].isdisjoint(options[h][0])
                                               for k, _ in others for h, _ in others):
                        if all(geometry.match(curve, e, WELD_SEAM_CM, progress) for _, e in others):
                            others = others[:1]
                    if len(others)+len(existing) != 1:
                        break
                    if others:
                        edge = others[0][1]
                    else:
                        h, j = existing[0]
                        edge = records[h]["edges"][j]
                        if records[h]["ids"][j] != a:
                            edge = _reverse(edge)
                    if not geometry.match(curve, edge, WELD_SEAM_CM, progress):
                        break
                    matched += 1
                    continue
                # An open rim has only single-owner edges all the way across.
                if not _open_rim(group, a, b, curve):
                    break
            else:
                # A full neighboring edge cannot also own a partial seam.
                # Only a matched grid can share the original short edges.
                external = {k for h in group for j, x in enumerate(records[h]["ids"])
                            for k, _ in users(x, records[h]["ids"][j-1]) if k not in group}
                if matched >= 2 and external <= partners:
                    keep.add(i)
        return keep

    def _open_rim(group, a, b, curve):
        paths = [(a, (), {a})]
        budget = geometry.budget(progress, steps=4096)
        while paths:
            try:
                budget.step()
            except _CurveBudgetExceeded:
                return False
            v, path, visited = paths.pop()
            for i in group.intersection(around[v]):
                loop = records[i]["ids"]
                j = loop.index(v)
                for step in (-1, 1):
                    z = loop[(j+step)%4]
                    if z != b and not group.issuperset(around[z]):
                        continue
                    if z in visited or len(users(v, z)) != 1:
                        continue
                    edge = records[i]["edges"][j] if step == 1 else _reverse(records[i]["edges"][j-1])
                    if path and not continuous(path, edge):
                        continue
                    if z == b:
                        if geometry.match(path+edge, curve, WELD_SEAM_CM, progress):
                            return True
                    else:
                        paths.append((z, path+edge, visited | {z}))
        return False

    active = set(range(len(options)))
    while active:
        valid = supported(active)
        if valid == active:
            break
        active = valid
    counts = Counter(h for i in active for h in options[i][0])
    active = {i for i in active if all(counts[h] == 1 for h in options[i][0])}
    while active:
        valid = supported(active)
        if valid == active:
            break
        active = valid
    placements = {}
    for i in active:
        for r in options[i][1]:
            for part in r["parts"]:
                placements[id(part)] = r if part is r["parts"][0] else None
    return [r for item in records if (r := placements.get(id(item), item)) is not None]


def _make_records(nodes, progress=None, skipped=None, merge_redundant_faces=True, geometry=None):
    progress = progress or _Progress()
    geometry = geometry or _Geometry()
    skipped = {} if skipped is None else skipped
    raw, positions, lengths = [], [], []
    siblings = defaultdict(list)
    split_keys = {node: _split_key(node) for node in nodes}
    for node, key in split_keys.items():
        if key is not None:
            siblings[key].append(node)
    for index, node in enumerate(nodes):
        progress(3 + 63 * index / len(nodes))
        key = split_keys[node]
        pair = key is not None and len(siblings[key]) == 2
        try:
            corners, edges, dimensions, handles = _surface_edges(geometry.read(node, pair, progress))
        except (ValueError, RuntimeError) as exc:
            skipped[node] = str(exc)
            continue
        raw.append({"node": node, "corners": corners, "edges": edges, "dimensions": dimensions,
                    "handles": handles, "pair": key if pair else None})
        positions.extend(corners)
        lengths.extend(_distance(corners[i], corners[(i + 1) % 4]) for i in range(4))
    if not positions:
        return [], [], 0.0
    diag = _length(tuple(max(p[a] for p in positions) - min(p[a] for p in positions) for a in range(3)))
    tolerance = min(WELD_SEAM_CM, max(diag * 1.0e-7, min(lengths or [diag]) * 1.0e-6, 1.0e-7))
    pairs = defaultdict(list)
    for r in raw:
        if r["pair"] is not None:
            pairs[r["pair"]].append(r)
    raw = [r for r in raw if r["pair"] is None]
    for pair in pairs.values():
        try:
            if len(pair) != 2:
                raise ValueError("Incomplete split surface pair")
            raw.append(_join_split_pair(pair, max(tolerance, SPLIT_SEAM_CM), progress, geometry))
        except ValueError as exc:
            for record in pair:
                _skip_record(skipped, record, exc)
    partitions = defaultdict(list)
    roots = {}
    for record in raw:
        node = record["node"]
        path = []
        parent = node
        while parent is not None and parent not in roots:
            path.append(parent)
            root = parent
            parent = parent.parent_node()
        if parent is not None:
            root = roots[parent]
        roots.update(dict.fromkeys(path, root))
        record["kind"] = _face_kind(record)
        layer = node.layer()
        # Loose top-level faces on one layer can form one surface network.
        record["partition"] = (None if root == node else root,
                               layer.name if layer is not None else None)
        partitions[record["partition"]].append(record)
    if merge_redundant_faces:
        replacements = {}
        for partition, items in partitions.items():
            merged = _merge_redundant(items, progress, geometry)
            partitions[partition] = merged
            for r in merged:
                if r.get("redundant"):
                    first, second = r["parts"]
                    replacements[id(first)] = r
                    replacements[id(second)] = None
        raw = [replacements.get(id(r), r) for r in raw if replacements.get(id(r), r) is not None]
    by_partition = {}
    for partition, items in partitions.items():
        if any(r["kind"] == "unnamed" for r in items):
            lengths = (math.dist(r["corners"][i], r["corners"][(i+1)%4])
                       for r in items for i in range(4))
            shortest = min((length for length in lengths if length > tolerance), default=0.0)
            by_partition[partition] = max(tolerance, min(0.001, 0.01 * shortest))

    welded = []

    def point_id(point, partition):
        strict = strict_cells[partition]
        relaxed = relaxed_cells.get(partition)
        strict_hits = {index for _, index in strict.near(point)}
        index = next(iter(strict_hits)) if len(strict_hits) == 1 else None
        if not strict_hits and relaxed is not None:
            index = relaxed.unique(point)
        if index is None:
            index = len(welded)
            welded.append(point)
            strict.add(point, index)
            if relaxed is not None:
                relaxed.add(point, index)
        return index

    strict_cells = defaultdict(lambda: _SpatialIndex(tolerance))
    relaxed_cells = {partition: _SpatialIndex(radius) for partition, radius in by_partition.items()
                     if radius > tolerance}
    retained = []
    # Geometric welding follows input order so changing a name alone cannot
    # move its anchor, split an existing seam or change the fit.
    for number, rec in enumerate(raw):
        if number % 64 == 0:
            progress()
        partition = rec["partition"]
        rec["ids"] = [point_id(point, partition) for point in rec["corners"]]
        if len(set(rec["ids"])) != 4:
            _skip_record(skipped, rec, "Degenerate face boundary")
            continue
        for part in rec.get("parts", ()):
            part["ids"] = [point_id(p, partition) for p in part["corners"]]
        retained.append(rec)
    conflicts = set()
    for partition, items in partitions.items():
        candidates = [r for r in items if r["node"] not in skipped]
        conflicts.update(_seam_conflicts(candidates, progress, geometry))
    for record in retained:
        if record["node"] in conflicts:
            _skip_record(skipped, record, "Nearby corners have different edge curves")
    retained = [r for r in retained if r["node"] not in conflicts]
    if merge_redundant_faces:
        retained = _merge_grids(retained, progress, geometry)
    return retained, welded, max([tolerance, *by_partition.values()])


def _seam_conflicts(records, progress, geometry):
    sides = defaultdict(list)
    for record in records:
        ids = record["ids"]
        for i, (a, b) in enumerate(zip(ids, ids[1:] + ids[:1])):
            sides[tuple(sorted((a, b)))].append((record, i, a > b))

    def oriented(side):
        record, i, reverse = side
        curve = record["edges"][i]
        return _reverse(curve) if reverse else curve

    verified, mismatches = Counter(), []
    for pair in sides.values():
        if len(pair) != 2:
            continue
        progress()
        a, b = map(oriented, pair)
        owner_a, owner_b = pair[0][0], pair[1][0]
        if geometry.shared_edge(a, b, progress):
            verified.update((owner_a["node"], owner_b["node"]))
        else:
            mismatches.append((owner_a, owner_b))
    counts = Counter(r["node"] for pair in mismatches for r in pair)
    # A patch with multiple bad seams can be isolated when each neighbor
    # disagrees only with that patch and has stronger verified shell support.
    outliers = {r["node"] for pair in mismatches for r in pair
                if r["kind"] == "unnamed" and counts[r["node"]] >= 2}
    for a, b in mismatches:
        for r, other in ((a, b), (b, a)):
            n, neighbor = r["node"], other["node"]
            if counts[neighbor] != 1 or verified[neighbor] <= verified[n]:
                outliers.discard(n)
    conflicts = set()
    for pair in mismatches:
        offenders = [r for r in pair if r["node"] in outliers]
        unknown = [r for r in pair if r["kind"] == "unnamed"]
        conflicts.update(r["node"] for r in offenders or unknown or pair)
    return conflicts


def _face_kind(record):
    node = record["node"]
    if record.get("parts"):
        node = node.parent_node()
    name = node.name.casefold().split("#", 1)[0].rstrip("0123456789_")
    if name == "subdivface":
        return "ordinary"
    if name == "subdivpatch":
        return "pole"
    return "unnamed"


def _infer_unnamed_fans(records, named_members=(), geometry=None, progress=None):
    """Recover split n-gons only when a neighboring full edge supports the rim."""
    radial_members = defaultdict(list)
    edge_counts, edge_curves = Counter(), {}

    def edges(loop):
        return [tuple(sorted((a, b))) for a, b in zip(loop, loop[1:] + loop[:1])]

    for index, record in enumerate(records):
        ids = record["ids"]
        edge_counts.update(edges(ids))
        for side, (a, b) in enumerate(zip(ids, ids[1:] + ids[:1])):
            curve = record["edges"][side]
            edge_curves[a, b], edge_curves[b, a] = curve, _reverse(curve)
        for v in ids:
            radial_members[v].append(index)

    candidates = []
    for hub, members in radial_members.items():
        size = len(members)
        kinds = {records[i]["kind"] for i in members}
        if (size < 3 or size == 4 or "ordinary" in kinds
                or ("unnamed" not in kinds and not any(records[i].get("reviewed_pole") for i in members))):
            continue
        if any(id(records[i]) in named_members for i in members):
            continue
        local = Counter()
        opposite = set()
        for i in members:
            ids = records[i]["ids"]
            local.update(edges(ids))
            opposite.add(ids[(ids.index(hub) + 2) % 4])
        spokes = [e for e in local if hub in e]
        rim = [e for e in local if hub not in e]
        if (len(spokes) != size or len(rim) != 2 * size
                or any(local[e] != 2 or edge_counts[e] != 2 for e in spokes)
                or any(local[e] != 1 or edge_counts[e] != 1 for e in rim)):
            continue
        adjacent = defaultdict(list)
        for a, b in rim:
            adjacent[a].append(b)
            adjacent[b].append(a)
        if any(len(neighbors) != 2 for neighbors in adjacent.values()):
            continue
        loop = [min(adjacent)]
        previous = None
        while len(loop) <= len(rim):
            nxt = next(v for v in adjacent[loop[-1]] if v != previous)
            if nxt in loop:
                break
            previous = loop[-1]
            loop.append(nxt)
        corners = [v for v in loop if v in opposite]
        if (nxt != loop[0] or len(loop) != 2 * size or len(corners) != size
                or any((a in opposite) == (b in opposite) for a, b in edges(loop))):
            continue
        counts = [edge_counts[e] for e in edges(corners)]
        if 1 in counts and max(counts) == 1:
            if geometry is not None:
                matched = True
                for a, b in zip(corners, corners[1:] + corners[:1]):
                    if (a, b) not in edge_curves:
                        continue
                    mid = loop[(loop.index(a)+1)%len(loop)]
                    if not geometry.match(edge_curves[a, mid] + edge_curves[mid, b],
                                          edge_curves[a, b], WELD_SEAM_CM, progress):
                        matched = False
                        break
                if not matched:
                    continue
            candidates.append((members, corners))

    uses = Counter(i for members, _ in candidates for i in members)
    return [(members, corners) for members, corners in candidates
            if all(uses[i] == 1 for i in members)]


def _fan_faces(records, geometry=None, progress=None):
    pole = [r for r in records if r["kind"] == "pole"]
    neighbors, by_vertex = defaultdict(set), defaultdict(list)
    edge_count = Counter()
    for i, rec in enumerate(pole):
        for vertex in rec["ids"]:
            by_vertex[vertex].append(i)
        for a, b in zip(rec["ids"], rec["ids"][1:] + rec["ids"][:1]):
            neighbors[a].add(b)
            neighbors[b].add(a)
            edge_count[tuple(sorted((a, b)))] += 1
    boundary = {v for edge, count in edge_count.items() if count == 1 for v in edge}
    consumed, merged = set(), []
    for center in sorted((v for v, n in neighbors.items() if len(n) >= 5), key=lambda v: (-len(neighbors[v]), v)):
        fan = [i for i in by_vertex[center] if i not in consumed]
        valence = len(neighbors[center])
        if len(fan) != valence or center in boundary:
            continue
        opposite = []
        for i in fan:
            ids = pole[i]["ids"]
            if len(ids) == 4 and center in ids:
                opposite.append(ids[(ids.index(center) + 2) % 4])
        # F-E-V pattern distinguishes an n-gon face point from a true
        # extraordinary vertex: a true pole is opposite mostly triangle points.
        triangle_ratio = sum(1 for v in opposite if len(neighbors[v]) == 3) / max(1, len(opposite))
        if len(opposite) >= 3 and triangle_ratio >= 0.60:
            continue
        local_edges = Counter()
        for i in fan:
            ids = pole[i]["ids"]
            for a, b in zip(ids, ids[1:] + ids[:1]):
                local_edges[tuple(sorted((a, b)))] += 1
        outer_edges = [edge for edge, count in local_edges.items() if count == 1 and center not in edge]
        adj = defaultdict(list)
        for a, b in outer_edges:
            adj[a].append(b)
            adj[b].append(a)
        if not adj or any(len(value) != 2 for value in adj.values()):
            continue
        loop, prev, cur = [min(adj)], None, min(adj)
        while True:
            nxts = [n for n in adj[cur] if n != prev]
            if not nxts:
                break
            nxt = min(nxts) if prev is None else nxts[0]
            if nxt == loop[0]:
                break
            if nxt in loop:
                loop = []
                break
            loop.append(nxt)
            prev, cur = cur, nxt
        if len(loop) < 3 or len(loop) != len(adj):
            continue
        # Each source quad contributes one original vertex opposite the
        # face point. Intervening edge points are not cage corners.
        corner_set = set(opposite)
        corners = [v for v in loop if v in corner_set]
        if (len(loop) != 2 * valence or len(corners) != valence
                or any((a in corner_set) == (b in corner_set)
                       for a, b in zip(loop, loop[1:] + loop[:1]))):
            continue
        merged.append({"face": corners, "source_records": [pole[i] for i in fan], "kind": "pole_fan"})
        consumed.update(fan)
    # Triangle pole faces can appear as three adjacent quad patches. Merge
    # only the strict F-E-V pattern used by the source Subd Reverse algorithm.
    tri_neighbors, tri_edges, tri_by_vertex = defaultdict(set), Counter(), defaultdict(list)
    remaining = [i for i in range(len(pole)) if i not in consumed]
    for i in remaining:
        ids = pole[i]["ids"]
        for vertex in set(ids):
            tri_by_vertex[vertex].append(i)
        for a, b in zip(ids, ids[1:] + ids[:1]):
            tri_neighbors[a].add(b)
            tri_neighbors[b].add(a)
            tri_edges[tuple(sorted((a, b)))] += 1
    tri_boundary = {v for edge, count in tri_edges.items() if count == 1 for v in edge}
    for center, candidate_fan in sorted(tri_by_vertex.items()):
        fan = [i for i in candidate_fan if i not in consumed]
        if len(fan) != 3 or center in tri_boundary:
            continue
        opposite = []
        local_edges = Counter()
        for i in fan:
            ids = pole[i]["ids"]
            if len(ids) == 4 and center in ids:
                opposite.append(ids[(ids.index(center) + 2) % 4])
            for a, b in zip(ids, ids[1:] + ids[:1]):
                local_edges[tuple(sorted((a, b)))] += 1
        if len(set(opposite)) != 3 or sum(1 for v in set(opposite) if len(tri_neighbors[v]) != 4) < 2:
            continue
        outer = [edge for edge, count in local_edges.items() if count == 1 and center not in edge]
        adj = defaultdict(list)
        for a, b in outer:
            adj[a].append(b)
            adj[b].append(a)
        if len(adj) != 6 or any(len(value) != 2 for value in adj.values()):
            continue
        loop = [min(adj)]
        previous, current = None, loop[0]
        while True:
            nxts = [v for v in adj[current] if v != previous]
            if not nxts:
                break
            nxt = nxts[0]
            if nxt == loop[0]:
                break
            if nxt in loop:
                loop = []
                break
            loop.append(nxt)
            previous, current = current, nxt
        corners = [v for v in loop if v in set(opposite)]
        if len(loop) == 6 and len(corners) == 3:
            merged.append({"face": corners, "source_records": [pole[i] for i in fan], "kind": "triangle_fan"})
            consumed.update(fan)
    # Resolve fully named fans before trying mixed or fully unnamed candidates.
    named_members = {id(pole[i]) for i in consumed}
    inferred = _infer_unnamed_fans(records, named_members, geometry, progress)
    inferred_members = {id(records[i]) for members, _ in inferred for i in members}
    output = [{"face": rec["ids"][:], "source_records": [rec], "kind": "ordinary"}
              for rec in records if rec["kind"] != "pole" and id(rec) not in inferred_members]
    output.extend(merged)
    output.extend({"face": corners, "source_records": [records[i] for i in members],
                   "kind": "triangle_fan" if len(corners) == 3 else "pole_fan"}
                  for members, corners in inferred)
    # Keep explicitly named pole patches that failed to form a fan.
    output.extend({"face": rec["ids"][:], "source_records": [rec], "kind": "unmerged_pole"}
                  for i, rec in enumerate(pole) if i not in consumed and id(rec) not in inferred_members)
    return output


def _edge_constraints(faces):
    result = {}
    for face in faces:
        segments = {}
        for rec in face["source_records"]:
            ids = rec["ids"]
            for side, (a, b) in enumerate(zip(ids, ids[1:] + ids[:1])):
                curve = rec["edges"][side]
                segments[a, b] = curve
                segments[b, a] = _reverse(curve)
        vertices = face["face"]
        for a, b in zip(vertices, vertices[1:] + vertices[:1]):
            key = tuple(sorted((a, b)))
            curve = segments.get((a, b))
            if curve is None:
                # A merged fan has two outer NURBS segments per cage edge.
                mids = [m for start, m in segments if start == a and (m, b) in segments]
                if len(mids) != 1:
                    raise ValueError("Ambiguous pole patch boundary")
                mid = mids[0]
                curve = segments[a, mid] + segments[mid, b]
            curve = curve if key == (a, b) else _reverse(curve)
            previous = result.get(key)
            if previous is None or len(curve) > len(previous):
                result[key] = curve
    return result


def _detect_creases(faces):
    # Compare the two endpoint planes per recovered edge. For a merged
    # fan the endpoints come from different patches on the same side.
    planes = defaultdict(list)
    for face in faces:
        normals = {}
        ids = face["face"]
        for rec in face["source_records"]:
            edges = rec["edges"]
            for i, v in enumerate(rec["ids"]):
                p = _xyz(edges[i][0][0])
                a = _vsub(rec["handles"][i][0], p)
                b = _vsub(rec["handles"][i - 1][1], p)
                n = (a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0])
                if _length(n) > 1e-9 * _length(a) * _length(b):
                    normals[v] = _vmul(n, 1.0 / _length(n))
        for a, b in zip(ids, ids[1:] + ids[:1]):
            planes[tuple(sorted((a, b)))].append(normals)
    candidates = set()
    for edge, sides in planes.items():
        if len(sides) != 2:
            continue
        x, y = sides
        if any(v in x and v in y and abs(_dot(x[v], y[v])) < math.cos(math.radians(2))
               for v in edge):
            candidates.add(edge)
    return candidates


def _limit_rows(faces, stencils, samples, creases):
    """Exact smooth Catmull-Clark limit masks after refinement to quads."""
    neighbors = defaultdict(Counter)
    diagonals = defaultdict(list)
    for face in faces:
        for i, v in enumerate(face):
            if v in samples:
                neighbors[v].update((face[i - 1], face[(i + 1) % 4]))
                diagonals[v].append(face[(i + 2) % 4])
    result = {}
    for v, ring in neighbors.items():
        boundary = [w for w, count in ring.items() if count == 1 or tuple(sorted((v, w))) in creases]
        n = len(ring)
        if len(boundary) > 2 or (len(boundary) == 2 and n == 2):
            result[v] = stencils[v]
            continue
        if len(boundary) == 2:
            terms = [(v, 4), (boundary[0], 1), (boundary[1], 1)]
            divisor = 6
        elif len(boundary) < 2 and len(diagonals[v]) == n:
            terms = [(v, n*n)] + [(w, 4) for w in ring] + [(w, 1) for w in diagonals[v]]
            divisor = n * (n + 5)
        else:
            raise ValueError("Invalid vertex neighborhood in recovered cage")
        result[v] = _combine_stencils([_scale_stencil(stencils[w], weight / divisor)
                                       for w, weight in terms])
    return result


def _refine_once(vertex_count, faces, stencils, creases):
    edge_faces, vertex_faces, vertex_neighbors = defaultdict(list), defaultdict(list), defaultdict(set)
    for fi, face in enumerate(faces):
        for v in face:
            vertex_faces[v].append(fi)
        for a, b in zip(face, face[1:] + face[:1]):
            edge = tuple(sorted((a, b)))
            edge_faces[edge].append(fi)
            vertex_neighbors[a].add(b)
            vertex_neighbors[b].add(a)
    face_points = [_average_stencils([stencils[v] for v in face]) for face in faces]
    new_stencils = []
    vertex_new = {}
    for v in range(len(stencils)):
        neighbours = sorted(vertex_neighbors[v])
        boundary_neighbours = [n for n in neighbours if len(edge_faces[tuple(sorted((v, n)))]) == 1 or tuple(sorted((v, n))) in creases]
        if len(boundary_neighbours) > 2 or len(neighbours) == len(boundary_neighbours) == 2:
            stencil = stencils[v]
        elif len(boundary_neighbours) >= 2:
            stencil = _combine_stencils([
                _scale_stencil(stencils[v], 0.75),
                _scale_stencil(stencils[boundary_neighbours[0]], 0.125),
                _scale_stencil(stencils[boundary_neighbours[1]], 0.125),
            ])
        elif neighbours and vertex_faces.get(v):
            n = len(neighbours)
            face_avg = _average_stencils([face_points[fi] for fi in vertex_faces[v]])
            edge_avg = _average_stencils([_average_stencils([stencils[v], stencils[nid]]) for nid in neighbours])
            stencil = _combine_stencils([
                _scale_stencil(face_avg, 1.0 / n),
                _scale_stencil(edge_avg, 2.0 / n),
                _scale_stencil(stencils[v], (n - 3.0) / n),
            ])
        else:
            stencil = dict(stencils[v])
        vertex_new[v] = len(new_stencils)
        new_stencils.append(stencil)
    edge_new = {}
    for edge, linked_faces in edge_faces.items():
        a, b = edge
        terms = [stencils[a], stencils[b]]
        if len(linked_faces) == 1 or edge in creases:
            stencil = _average_stencils(terms)
        else:
            terms.extend(face_points[fi] for fi in linked_faces[:2])
            stencil = _average_stencils(terms)
        edge_new[edge] = len(new_stencils)
        new_stencils.append(stencil)
    face_new = {}
    for fi, face in enumerate(faces):
        face_new[fi] = len(new_stencils)
        new_stencils.append(_average_stencils([stencils[v] for v in face]))
    refined_faces = []
    for fi, face in enumerate(faces):
        for i, vertex in enumerate(face):
            prev = face[(i - 1) % len(face)]
            nxt = face[(i + 1) % len(face)]
            refined_faces.append([
                vertex_new[vertex], edge_new[tuple(sorted((vertex, nxt)))],
                face_new[fi], edge_new[tuple(sorted((prev, vertex)))],
            ])
    return refined_faces, new_stencils, vertex_new, edge_new


def _average_stencils(rows):
    out = defaultdict(float)
    for row in rows:
        for i, value in row.items():
            out[i] += value / len(rows)
    return dict(out)


def _scale_stencil(stencil, scale):
    return {index: value * scale for index, value in stencil.items()}


def _combine_stencils(rows):
    out = defaultdict(float)
    for row in rows:
        for index, value in row.items():
            out[index] += value
    return dict(out)


def _corner_rows(faces, count, creases, include_midpoints=True):
    # One refinement converts n-gons to quads. Original vertex IDs are preserved.
    stencils = [{i: 1.0} for i in range(count)]
    quads, refined, _, mid = _refine_once(count, faces, stencils, creases)
    sharp = {tuple(sorted((v, mid[e]))) for e in creases for v in e}
    samples = {v for f in faces for v in f}
    if include_midpoints:
        samples.update(mid.values())
    return _limit_rows(quads, refined, samples, sharp), mid


def _crease_descriptors(faces, creases):
    result, seen = [], set()
    for fi, face in enumerate(faces):
        for i, a in enumerate(face):
            edge = tuple(sorted((a, face[(i + 1) % len(face)])))
            if edge in creases and edge not in seen:
                result.append((fi, i, 1.0))
                seen.add(edge)
    return result


def _solve_positions(base_positions, rows, targets, regularization, edge_pairs, fixed, progress):
    count = len(base_positions)
    diagonal = [regularization] * count
    rhs = [[regularization * base_positions[i][axis] for axis in range(3)] for i in range(count)]
    for row, target in zip(rows, targets):
        for i, ai in row.items():
            diagonal[i] += ai * ai
            for axis in range(3):
                rhs[i][axis] += ai * target[axis]
    def multiply(x):
        out = [regularization * x[i] for i in range(count)]
        for row in rows:
            value = sum(coef * x[i] for i, coef in row.items())
            for i, coef in row.items():
                out[i] += coef * value
        return out
    solved_axes = []
    for axis in range(3):
        x = [p[axis] for p in base_positions]
        r = [rhs[i][axis] - value for i, value in enumerate(multiply(x))]
        z = [0.0 if i in fixed else r[i] / max(diagonal[i], 1e-12) for i in range(count)]
        p = z[:]
        rz = sum(r[i] * z[i] for i in range(count))
        initial = math.sqrt(max(rz, 0.0))
        for step in range(min(600, max(50, count * 2))):
            progress(74 + axis * 7 + min(6, step / 8))
            ap = multiply(p)
            denom = sum(p[i] * ap[i] for i in range(count))
            if abs(denom) < 1e-24:
                break
            alpha = rz / denom
            x = [x[i] + alpha * p[i] for i in range(count)]
            r = [r[i] - alpha * ap[i] for i in range(count)]
            z = [0.0 if i in fixed else r[i] / max(diagonal[i], 1e-12) for i in range(count)]
            next_rz = sum(r[i] * z[i] for i in range(count))
            if math.sqrt(max(next_rz, 0.0)) <= max(initial * 1e-8, 1e-10):
                break
            beta = next_rz / max(rz, 1e-30)
            p = [z[i] + beta * p[i] for i in range(count)]
            rz = next_rz
        solved_axes.append(x)
    proposed = [(solved_axes[0][i], solved_axes[1][i], solved_axes[2][i]) for i in range(count)]
    incident = [[] for _ in range(count)]
    # Bound displacement by local edge scale, with a fallback for isolated vertices.
    lengths = []
    for a, b in edge_pairs:
        length = _distance(base_positions[a], base_positions[b])
        if length > 1e-12:
            lengths.append(length)
            incident[a].append(length)
            incident[b].append(length)
    lengths.sort()
    global_scale = lengths[len(lengths) // 2] if lengths else 1.0
    bounded = []
    for i, point in enumerate(proposed):
        scale = sorted(incident[i])[len(incident[i]) // 2] if incident[i] else global_scale
        delta = _vsub(point, base_positions[i])
        limit = max(scale * 1.6, 1e-8)
        bounded.append(_vadd(base_positions[i], _vmul(delta, limit / _length(delta))) if _length(delta) > limit else point)
    return bounded


def _fit_positions(faces, positions, regularization, creases, progress, geometry, check_deviation=True):
    cage_faces = [face["face"] for face in faces]
    all_edges = {tuple(sorted(edge)) for face in cage_faces for edge in zip(face, face[1:] + face[:1])}
    stencils, mid = _corner_rows(cage_faces, len(positions), creases, check_deviation)
    used = sorted({v for edge in all_edges for v in edge})
    fixed = {v for v, count in Counter(v for f in cage_faces for v in f).items() if count == 1}
    rows = [stencils[v] for v in used]
    targets = [positions[v] for v in used]
    # Solve the inverse limit map at the actual NURBS edge junctions.
    # Equal arc lengths do not correspond to equal subdivision parameters.
    # Keep only weak damping here: each junction supplies one independent row.
    solved = _solve_positions(positions, rows, targets, regularization * 1e-5, all_edges, fixed, progress)
    if not check_deviation:
        return solved, len(rows), None
    worst = 0.0
    for index, (edge, curve) in enumerate(_edge_constraints(faces).items()):
        if index % 32 == 0:
            progress(94 + 4 * index / len(all_edges))
        row = stencils[mid[edge]]
        point = tuple(sum(weight * solved[v][k] for v, weight in row.items()) for k in range(3))
        try:
            worst = max(worst, geometry.nearest(point, curve, progress)[0])
        except _CurveBudgetExceeded:
            # Geometry is already solved. Do not report an unverified gap.
            return solved, len(rows), None
    return solved, len(rows), worst * 10.0


def _recoverable_regions(faces, skipped, geometry, progress):
    by_edge, by_polygon = defaultdict(list), defaultdict(list)
    for i, data in enumerate(faces):
        face = data["face"]
        by_polygon[frozenset(face)].append(i)
        for a, b in zip(face, face[1:] + face[:1]):
            by_edge[tuple(sorted((a, b)))].append(i)
    bad = {i for users in by_edge.values() if len(users) > 2 for i in users}
    bad.update(i for users in by_polygon.values() if len(users) > 1 for i in users)
    for i in bad:
        for record in faces[i]["source_records"]:
            _skip_record(skipped, record, "Duplicate face or non-manifold edge")
    boundaries = {}
    for i, face in enumerate(faces):
        if i in bad:
            continue
        if i % 64 == 0:
            progress()
        try:
            boundaries[i] = _edge_constraints([face])
        except ValueError as exc:
            bad.add(i)
            for record in face["source_records"]:
                _skip_record(skipped, record, exc)
    for edge, users in by_edge.items():
        if len(users) != 2 or any(i not in boundaries for i in users):
            continue
        a, b = users
        if not geometry.shared_edge(boundaries[a][edge], boundaries[b][edge], progress):
            for i in users:
                bad.add(i)
                for record in faces[i]["source_records"]:
                    _skip_record(skipped, record, "Recovered shared NURBS boundaries disagree")
    # A contradictory winding cycle cannot be realized. Cut the conflicting
    # face pair and rebuild connectivity instead of discarding the whole shell.
    while True:
        active = [i for i in range(len(faces)) if i not in bad]
        try:
            _face_flips([faces[i] for i in active])
        except _WindingConflict as exc:
            for i in (active[j] for j in exc.indices):
                bad.add(i)
                for record in faces[i]["source_records"]:
                    _skip_record(skipped, record, exc)
        else:
            break
    adjacent = defaultdict(list)
    for users in by_edge.values():
        remaining = [i for i in users if i not in bad]
        if len(remaining) == 2:
            a, b = remaining
            adjacent[a].append(b)
            adjacent[b].append(a)
    unseen = set(range(len(faces))) - bad
    while unseen:
        first = min(unseen)
        unseen.remove(first)
        stack, region = [first], []
        while stack:
            i = stack.pop()
            region.append(faces[i])
            for j in adjacent[i]:
                if j in unseen:
                    unseen.remove(j)
                    stack.append(j)
        yield region


def _region_geometry(region, positions):
    vertex_users, edge_users = defaultdict(list), defaultdict(list)
    for i, data in enumerate(region):
        face = data["face"]
        for a, b in zip(face, face[1:] + face[:1]):
            vertex_users[a].append(i)
            edge_users[tuple(sorted((a, b)))].append(i)
    links = defaultdict(lambda: defaultdict(list))
    for edge, users in edge_users.items():
        if len(users) == 2:
            a, b = users
            for v in edge:
                links[v][a].append(b)
                links[v][b].append(a)
    # Local cuts can leave separate face fans touching at one vertex. Give
    # each fan its own vertex at the same position, without removing its faces.
    points, ids = [], {}
    for v, users in sorted(vertex_users.items()):
        for first in users:
            if (first, v) in ids:
                continue
            index = len(points)
            points.append(positions[v])
            stack = [first]
            ids[first, v] = index
            while stack:
                for other in links[v][stack.pop()]:
                    if (other, v) not in ids:
                        ids[other, v] = index
                        stack.append(other)
    local = []
    for i, data in enumerate(region):
        face = [ids[i, v] for v in data["face"]]
        source = []
        for record in data["source_records"]:
            for v in record["ids"]:
                if (i, v) not in ids:
                    # Spoke and intermediate rim vertices are used only to
                    # trace the NURBS boundary of this recovered face.
                    ids[i, v] = len(points)
                    points.append(positions[v])
            source.append(dict(record, ids=[ids[i, v] for v in record["ids"]]))
        local.append(dict(data, face=face, source_records=source))
    return local, points


def _validate_faces(faces):
    edge_users, vertex_users = defaultdict(list), defaultdict(list)
    for i, face in enumerate(faces):
        if len(face) < 3 or len(set(face)) != len(face):
            raise ValueError("Recovered topology contains a degenerate face")
        for a, b in zip(face, face[1:] + face[:1]):
            edge_users[tuple(sorted((a, b)))].append(i)
            vertex_users[a].append(i)
    if any(len(users) > 2 for users in edge_users.values()):
        raise ValueError("Recovered topology is non-manifold; no Alias object was created")
    incident_edges = defaultdict(list)
    for edge, users in edge_users.items():
        if len(users) == 2:
            for v in edge:
                incident_edges[v].append(users)
    for v, uses in vertex_users.items():
        pending = set(uses)
        neighbors = defaultdict(list)
        for a, b in incident_edges[v]:
            neighbors[a].append(b)
            neighbors[b].append(a)
        stack = [pending.pop()]
        while stack:
            for face in neighbors[stack.pop()]:
                if face in pending:
                    pending.remove(face)
                    stack.append(face)
        if pending:
            raise ValueError("Recovered faces touch only at a corner; no Alias object was created")


class _WindingConflict(ValueError):
    def __init__(self, a, b):
        super().__init__("Contradictory face winding at shared edge")
        self.indices = a, b


def _face_flips(faces):
    users = defaultdict(list)
    for fi, face in enumerate(faces):
        for a, b in zip(face["face"], face["face"][1:] + face["face"][:1]):
            users[tuple(sorted((a, b)))].append((fi, 1 if a < b else -1))
    links = defaultdict(list)
    for refs in users.values():
        if len(refs) > 2:
            raise ValueError("Recovered topology is non-manifold; no Alias object was created")
        if len(refs) == 2:
            (a, direction_a), (b, direction_b) = refs
            links[a].append((b, direction_a == direction_b))
            links[b].append((a, direction_a == direction_b))
    flipped, visited = set(), set()
    for root in range(len(faces)):
        if root in visited:
            continue
        visited.add(root)
        queue = deque([root])
        while queue:
            current = queue.popleft()
            for other, must_flip in links[current]:
                desired = (current in flipped) ^ must_flip
                if other in visited:
                    if (other in flipped) != desired:
                        raise _WindingConflict(current, other)
                    continue
                visited.add(other)
                if desired:
                    flipped.add(other)
                queue.append(other)
    return flipped


def _orient_faces(faces):
    """Propagate winding so every shared edge is used in opposite directions."""
    for fi in _face_flips(faces):
        faces[fi]["face"].reverse()


class _Review:
    """Freeze the source selection and retain exact edge ownership for this tool."""
    def __init__(self, nodes, progress):
        self.nodes = nodes
        self.geometry = _Geometry()
        self.skipped = {}
        self.auto, self.positions, self.tol = _make_records(nodes, progress, self.skipped, geometry=self.geometry)
        if not self.auto:
            raise ValueError("No recoverable surface patches.")
        self.parts, self.owners = [], defaultdict(list)
        self.edge_keys, self.by_node = {}, {}
        self.groups, self.poles, self.edges = {}, set(), set()
        self.auto_faces = _fan_faces(self.auto, self.geometry, progress)
        inferred = {id(r) for f in self.auto_faces
                    if f["kind"] != "ordinary"
                    for r in f["source_records"]}
        for r in self.auto:
            group = []
            for part in r["parts"] if r.get("redundant") else [r]:
                i = len(self.parts)
                self.parts.append(part)
                group.append(i)
                if id(r) in inferred:
                    self.poles.add(i)
                for source in _source_parts(part):
                    self.by_node[source["node"]] = i
                ids = part["ids"]
                for j, v in enumerate(ids):
                    key = (part["partition"], *sorted((v, ids[(j+1)%4])))
                    self.owners[key].append((i, j))
                    self.edge_keys[i, j] = key
            self.groups[frozenset(group)] = r
        self.shared = set()
        for key, uses in self.owners.items():
            if len(uses) != 2:
                continue
            (a, j), (b, k) = uses
            left, right = self.parts[a], self.parts[b]
            if left.get("parts") or right.get("parts"):
                continue
            if left["ids"][j] != right["ids"][(k+1)%4]:
                continue
            if self.geometry.shared_edge(left["edges"][j], _reverse(right["edges"][k]), progress):
                self.shared.add(key)
        for group in self.groups:
            if len(group) > 1:
                for i in group:
                    for j in range(4):
                        key = self.edge_keys[i, j]
                        if key in self.shared and all(h in group for h, _ in self.owners[key]):
                            self.edges.add(key)
        self.defaults = self.edges.copy(), self.poles.copy()

    def snapshot(self):
        return frozenset(self.edges), frozenset(self.poles)

    def signature(self):
        # Numeric edge/face ids are local to one classification, never global.
        return (tuple(tuple((p["node"], self.geometry.surfaces[p["node"]]) for p in _source_parts(part))
                      for part in self.parts), self.edge_keys.copy(), self.defaults, self.shared)

    def pole_groups(self, hits):
        pending_hits = {i for i in hits if 0 <= i < len(self.parts)}
        while pending_hits:
            group = set()
            pending = [pending_hits.pop()]
            while pending:
                i = pending.pop()
                if i in group:
                    continue
                group.add(i)
                for j in range(4):
                    key = self.edge_keys[i, j]
                    if key in self.edges:
                        pending.extend(k for k, _ in self.owners[key] if k not in group)
            pending_hits.difference_update(group)
            yield group

    def ambiguous(self, mode, hits):
        if mode == "edge":
            return len(hits) > 1
        return len(hits) > 1 and not hits <= next(self.pole_groups(hits), set())

    def edit(self, mode, hits, operation):
        if mode == "edge":
            target = self.edges
            hits = hits & self.shared
        else:
            target = self.poles
            # A logical face may consist of multiple NURBS patches.
            groups = self.pole_groups(hits)
            hits = set()
            for group in groups:
                # Toggle once per logical face. A newly merged, mixed group
                # becomes fully selected on the first click.
                if operation == "toggle" and not group <= target:
                    hits.update(group - target)
                else:
                    hits.update(group)
        if operation == "add":
            target.update(hits)
        elif operation == "remove":
            target.difference_update(hits)
        else:
            target.symmetric_difference_update(hits)
        self.prepared = None

    prepared = None

    def resolve(self, progress):
        if self.prepared is not None:
            return self.prepared
        if (self.edges, self.poles) == self.defaults:
            return self.auto
        links = defaultdict(set)
        for key in self.edges:
            (i, _), (k, _) = self.owners[key]
            links[i].add(k)
            links[k].add(i)
        visited, result = set(), []
        for i, part in enumerate(self.parts):
            if i in visited:
                continue
            progress()
            group, pending = set(), [i]
            while pending:
                h = pending.pop()
                if h not in group:
                    group.add(h)
                    pending.extend(links[h]-group)
            visited.update(group)
            for h in group:
                for j in range(4):
                    key = self.edge_keys[h, j]
                    if (key in self.shared and key not in self.edges
                            and all(k in group for k, _ in self.owners[key])):
                        raise ValueError("Unselected seam still enclosed. Remove the rest of its cut or reselect it.")
            original = self.groups.get(frozenset(group))
            if original is not None:
                r = dict(original)
            elif len(group) == 1:
                r = dict(part)
            else:
                ordered = sorted(group)
                members = [self.parts[k] for k in ordered]
                local = {part: index for index, part in enumerate(ordered)}
                selected = {frozenset((local[k], j) for k, j in self.owners[key])
                            for k in ordered for side in range(4)
                            if (key := self.edge_keys[k, side]) in self.edges}
                r = _merge_grids(members, progress, self.geometry, selected_seams=selected)
                if not r:
                    if self.geometry.budget_exhausted:
                        raise ValueError("Could not verify the merge within the NURBS work budget. Review a smaller selection.")
                    raise ValueError("Merge needs one smooth four-sided region. Check seams near " + part["node"].name)
            if original is None and len(group) > 1:
                r["manual_outline"] = True
            if group & self.poles and not group <= self.poles:
                raise ValueError("Mixed pole selection inside a merge. Select all or none of its patches.")
            r["reviewed_pole"] = group <= self.poles
            r["kind"] = "pole" if r["reviewed_pole"] else "ordinary"
            result.append(r)
        self._validate_manual_rims(result, progress)
        return result

    def _validate_manual_rims(self, records, progress):
        # A manual merge can swallow a corner on the perimeter. Verify that
        # any retained patch that shares the short edge also has the full rim.
        changed = {i for i, r in enumerate(records) if r.get("manual_outline")}
        if not changed:
            return
        owner = {self.by_node[p["node"]]: i for i, r in enumerate(records) for p in _source_parts(r)}
        rims = [_edge_constraints([{"face": r["ids"], "source_records": [r]}]) for r in records]
        for key in self.shared:
            (a, j), (b, k_side) = self.owners[key]
            i, k = owner[a], owner[b]
            if i == k:
                continue
            edge = key[1:]
            if edge in rims[i] and edge in rims[k]:
                continue
            # Existing groups may be split explicitly with Clear All. Only
            # reject a new merge that would introduce a partial seam.
            if i not in changed and k not in changed:
                continue
            first, second = self.parts[a]["edges"][j], self.parts[b]["edges"][k_side]
            if not any(_contains_span_run(rims[i][e], first) and _contains_span_run(rims[k][e], second)
                       and self.geometry.match(rims[i][e], rims[k][e], WELD_SEAM_CM, progress)
                       for e in rims[i].keys() & rims[k].keys()):
                if self.geometry.budget_exhausted:
                    raise ValueError("Could not verify the shared rim within the NURBS work budget. Review a smaller selection.")
                raise ValueError("Merge leaves a partial shared edge. Adjust the selected merge edges.")


def run(
    sample_tolerance_mm=None,
    regularization=SOLVE_REGULARIZATION,
    name_prefix="Reverse",
    progress=None,
    *,
    merge_redundant_faces=True,
    detect_creases=True,
    check_deviation=True,
    review=None,
):
    """Recover a SubD cage from the currently picked Alias surface faces."""
    global _LAST_CREATED_NAMES, _LAST_RUN_CONTEXT
    started = time.perf_counter()
    _LAST_CREATED_NAMES = []
    _LAST_RUN_CONTEXT = None
    # Accepted only for compatibility with older scripts. No tessellation.
    del sample_tolerance_mm
    regularization = float(regularization)
    name_prefix = str(name_prefix).strip()
    if not math.isfinite(regularization) or not 1.0e-4 <= regularization <= 2.0e-2:
        raise ValueError("Solver regularization must be between 0.0001 and 0.02.")
    if not name_prefix:
        raise ValueError("Output name prefix cannot be empty.")
    progress = progress or _Progress()
    progress(1)
    nodes = review.nodes if review is not None else _selected_surface_nodes(progress)
    if not nodes:
        raise ValueError("请先在 Alias 中选中一个或多个用于逆向的 NURBS 面。")
    skipped = {}
    if review is None:
        geometry = _Geometry()
        records, positions, _tolerance = _make_records(nodes, progress, skipped, merge_redundant_faces, geometry)
    else:
        geometry = review.geometry
        records, positions, _tolerance = review.resolve(progress), review.positions, review.tol
        skipped.update(review.skipped)
    progress(67)
    classified = (review.auto_faces if review is not None and records is review.auto else
                  _fan_faces(records, geometry, progress))
    regions = list(_recoverable_regions(classified, skipped, geometry, progress))
    created, cage_maps, outputs, faces = [], [], [], []
    crease_count = constraint_count = 0
    midpoint_error = 0.0 if check_deviation else None
    output_index = 1
    occupied = {node.name.casefold() for node in alias_api.iter_dag()}
    try:
        for number, component_face_data in enumerate(regions, 1):
            progress(67 + 31 * (number - 1) / len(regions))
            local, region_positions = _region_geometry(component_face_data, positions)
            component = [data["face"] for data in local]
            def region_progress(value=None):
                if value is None:
                    progress()
                else:
                    progress(67 + 31 * (number - 1 + (value - 67) / 31) / len(regions))
            try:
                _orient_faces(local)
                _validate_faces(component)
                creases = _detect_creases(local) if detect_creases else set()
                solved, constraints, gap = _fit_positions(
                    local, region_positions, regularization, creases, region_progress, geometry, check_deviation)
            except ValueError as exc:
                for data in component_face_data:
                    for record in data["source_records"]:
                        _skip_record(skipped, record, exc)
                continue
            used = sorted({vertex for face in component for vertex in face})
            remap = {old: new for new, old in enumerate(used)}
            local_faces = [[remap[v] for v in face] for face in component]
            flat_vertices = [coordinate for old in used for coordinate in solved[old]]
            counts = [len(face) for face in local_faces]
            indices = [vertex for face in local_faces for vertex in face]
            subdiv = alias_api.AlSubdiv()
            outputs.append(subdiv)
            sharp = _crease_descriptors(component, creases)
            try:
                status = subdiv.create_from_face_topology(flat_vertices, counts, indices, sharp)
            except RuntimeError as exc:
                status = exc
            if status != alias_api.AlStatusCode.Success:
                _delete_if_valid(subdiv, "Could not remove a rejected Alias SubD output")
                outputs.pop()
                for data in component_face_data:
                    for record in data["source_records"]:
                        _skip_record(skipped, record, "Alias rejected the SubD topology (status %s)" % status)
                continue
            node = subdiv.subdiv_node()
            while True:
                candidate = "%s_%03d" % (name_prefix, output_index)
                output_index += 1
                if candidate.casefold() not in occupied:
                    break
            node.name = candidate
            created.append(node.name)
            cage_maps.append({
                "name": node.name,
                "vertices": [tuple(solved[old]) for old in used],
                "faces": [
                    {"vertices": local_face,
                     "source_records": [part for r in face_data["source_records"] for part in _source_parts(r)],
                     "kind": face_data["kind"]}
                    for local_face, face_data in zip(local_faces, component_face_data)
                ],
            })
            faces.extend(component_face_data)
            crease_count += len(creases)
            constraint_count += constraints
            if check_deviation:
                midpoint_error = (max(midpoint_error, gap)
                                  if midpoint_error is not None and gap is not None else None)
        _require(alias_api.do_updates(True), "Cannot update SubD output")
        alias_api.redraw_screen()
        progress(100)
    except Exception as exc:
        failures = []
        for obj in reversed(outputs):
            try:
                _delete_if_valid(obj, "Could not remove an incomplete SubD output")
            except Exception as failure:
                failures.append(str(failure))
        if failures:
            raise RuntimeError(str(exc) + " | " + "; ".join(failures)) from exc
        raise
    for node, reason in skipped.items():
        print("Subd Reverse skipped %s: %s" % (node.name, reason))
    if not created:
        detail = next(iter(skipped.values()), "No recoverable surface topology")
        raise ValueError("No SubD created. Skipped %d patches. %s" % (len(skipped), detail))
    used_records = {id(r) for data in faces for r in data["source_records"]}
    records = [r for r in records if id(r) in used_records]
    source_records = [part for r in records for part in _source_parts(r)]
    used_nodes = [p["node"] for p in source_records]
    classification = {
        "elapsed_seconds": time.perf_counter() - started,
        "control_vertex_count": sum(len(cage["vertices"]) for cage in cage_maps),
        "source_surface_count": len(nodes),
        "recovered_surface_count": len(used_nodes),
        "crease_count": crease_count,
        "skipped_surface_count": len(skipped),
        "midpoint_error_mm": midpoint_error,
        "curve_budget_exhausted": geometry.budget_exhausted or (check_deviation and midpoint_error is None),
        "trimmed_pairs": sum(geometry.surfaces[p["node"]][-1]
                             for r in records if r.get("parts") for p in _source_parts(r)),
        "split_pairs": sum(bool(r.get("parts")) and not r.get("redundant") for r in records),
        "merged_pairs": sum(len(r.get("parts", ())) == 2 and bool(r.get("redundant")) for r in records),
        "merged_grids": sum(len(r.get("parts", ())) >= 4 for r in records),
        "source_name_prefix_histogram": dict(sorted(Counter(
            str(node.name).casefold().split("#", 1)[0] for node in nodes
        ).items())),
        "source_cv_grid_histogram": dict(sorted(Counter(
            "%dx%d" % record["dimensions"] for record in records
        ).items())),
        "record_kind_histogram": dict(sorted(Counter(record["kind"] for record in records).items())),
        "inferred_face_kind_histogram": dict(sorted(Counter(face["kind"] for face in faces).items())),
        "inferred_face_count": len(faces),
        "inferred_component_count": len(created),
        "corner_weld_tolerance_cm": _tolerance,
    }
    _LAST_CREATED_NAMES = list(created)
    # The validator uses source IDs, corners and node mappings.
    source_records = [{key: value for key, value in record.items() if key not in ("edges", "handles")}
                      for record in source_records]
    _LAST_RUN_CONTEXT = {
        "complete": not skipped and len(used_nodes) == len(nodes) and set(used_nodes) == set(nodes),
        "source_nodes": used_nodes,
        "skipped": [(node.name, reason) for node, reason in skipped.items()],
        "records": source_records,
        "positions": positions,
        "classification": classification,
        "cages": cage_maps,
        "outputs": outputs,
    }
    print("Subd Reverse %s: %d NURBS faces -> %d control cage(s), %d faces, %d junction constraints." % (
        PLUGIN_VERSION, len(nodes), len(created), len(faces), constraint_count))
    print("Created: " + ", ".join(created))
    return created


@plugin(
    name="Subd Reverse",
    description="Subd Reverse 可从所选 NURBS 曲面的边缘重建 SubD 细分物体，自动识别极点面和可合并的边。选中曲面或物体，按空格预览。可通过 `Merge Edge` 和 `Pole Face` 调整预选，再按空格或点 `Accept` 生成。 ",
    author="61+",
    version="0.6.1",
    alias_min_version=(2027, 1),
)
class _SubDReversePlugin:
    pass


@plugin_init
def _register_search_path():
    if os.name != "nt" or not os.getenv("APPDATA"):
        return
    try:
        config = _alias_preferences_file()
        source = Path(__file__).resolve()
        target = _installed_script()
        _copy_to_scripts(source, target)
        try:
            _, current, _ = _read_plugin_search_path(config)
        except FileNotFoundError:
            pass  # A new Alias profile may only save its preferences at exit.
        else:
            if source == target and _with_scripts_search_path(current) == current:
                return
        python = Path(sys.executable).parent / "Python" / "python.exe"
        if not python.is_file():
            python = Path(sys.base_prefix) / "python.exe"
        subprocess.Popen(
            [str(python), "-I", str(target), _SEARCH_PATH_WORKER_ARG,
             str(os.getpid()), str(config), str(source)],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP,
        )
    except (OSError, ValueError) as exc:
        print(f"Subd Reverse: could not complete shared installation: {exc}")


# Alias resolves a literal icon path while decorating the tool class.
_ICON_SVG = base64.b64decode(
    b"PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciIHdpZHRoPSI2NCIgaGVpZ2h0PSI2NCIgdmlld0JveD0i"
    b"MCAwIDY0IDY0Ij4KPGRlZnM+PGxpbmVhckdyYWRpZW50IGlkPSJnb2xkIiB4Mj0iLjciIHkyPSIxIj48c3RvcCBzdG9wLWNv"
    b"bG9yPSIjZmZmMDlhIi8+PHN0b3Agb2Zmc2V0PSIuNSIgc3RvcC1jb2xvcj0iI2ZmYzQzYyIvPjxzdG9wIG9mZnNldD0iMSIg"
    b"c3RvcC1jb2xvcj0iI2VmOTUwYyIvPjwvbGluZWFyR3JhZGllbnQ+PGxpbmVhckdyYWRpZW50IGlkPSJzaWx2ZXIiIHgyPSIu"
    b"NSIgeTI9IjEiPjxzdG9wIHN0b3AtY29sb3I9IiNmZmYiLz48c3RvcCBvZmZzZXQ9IjEiIHN0b3AtY29sb3I9IiNjNmNiZDAi"
    b"Lz48L2xpbmVhckdyYWRpZW50PjxsaW5lYXJHcmFkaWVudCBpZD0iYmx1ZSIgeDI9Ii44IiB5Mj0iMSI+PHN0b3Agc3RvcC1j"
    b"b2xvcj0iIzgzZDhmZiIvPjxzdG9wIG9mZnNldD0iMSIgc3RvcC1jb2xvcj0iIzA4N2FjNSIvPjwvbGluZWFyR3JhZGllbnQ+"
    b"PC9kZWZzPgo8ZyBzdHJva2UtbGluZWpvaW49InJvdW5kIiBzdHJva2UtbGluZWNhcD0icm91bmQiPjxwYXRoIGQ9Ik0yOSAx"
    b"OSBRNDMgMTMgNjAgMjMgUTQ4IDMzIDQ4IDQ3IFEzNSAzOSAyMyA0MiBRMjMgMjggMjkgMTlaIiBmaWxsPSJ1cmwoI3NpbHZl"
    b"cikiIHN0cm9rZT0iIzc3N2Q4MiIgc3Ryb2tlLXdpZHRoPSIxLjQiLz48ZyBmaWxsPSJub25lIiBzdHJva2U9IiM5Mjk5OWYi"
    b"IHN0cm9rZS13aWR0aD0iMSI+PHBhdGggZD0iTTM5IDE3IFEyOSAyOCAzMCA0MSBNNDkgMTkgUTM5IDMwIDM5IDQzIE0yNiAy"
    b"NiBRNDEgMjMgNTQgMzAgTTI0IDM0IFEzOCAzMSA1MCAzOCIvPjwvZz48ZyBmaWxsPSIjZmZmIiBzdHJva2U9IiM3MzdhODAi"
    b"IHN0cm9rZS13aWR0aD0iLjg1Ij48cmVjdCB4PSIyOCIgeT0iMTciIHdpZHRoPSIzIiBoZWlnaHQ9IjMiIHJ4PSIuNSIvPjxy"
    b"ZWN0IHg9IjM4IiB5PSIxNS41IiB3aWR0aD0iMyIgaGVpZ2h0PSIzIiByeD0iLjUiLz48cmVjdCB4PSI0OCIgeT0iMTcuNSIg"
    b"d2lkdGg9IjMiIGhlaWdodD0iMyIgcng9Ii41Ii8+PHJlY3QgeD0iNTgiIHk9IjIxIiB3aWR0aD0iMyIgaGVpZ2h0PSIzIiBy"
    b"eD0iLjUiLz48cmVjdCB4PSI1MiIgeT0iMjgiIHdpZHRoPSIzIiBoZWlnaHQ9IjMiIHJ4PSIuNSIvPjxyZWN0IHg9IjQ4IiB5"
    b"PSIzNiIgd2lkdGg9IjMiIGhlaWdodD0iMyIgcng9Ii41Ii8+PHJlY3QgeD0iNDYuNSIgeT0iNDQuNSIgd2lkdGg9IjMiIGhl"
    b"aWdodD0iMyIgcng9Ii41Ii8+PHJlY3QgeD0iNDAiIHk9IjI1IiB3aWR0aD0iMyIgaGVpZ2h0PSIzIiByeD0iLjUiLz48cmVj"
    b"dCB4PSIzNiIgeT0iMzIiIHdpZHRoPSIzIiBoZWlnaHQ9IjMiIHJ4PSIuNSIvPjwvZz48cGF0aCBkPSJNMTUgMjMgUTI4IDE3"
    b"IDQ0IDI4IFEzMiAzOSAzMSA1MyBRMTYgNDQgNCA0OSBRNiAzMyAxNSAyM1oiIGZpbGw9InVybCgjZ29sZCkiIHN0cm9rZT0i"
    b"I2EzNmIxOSIgc3Ryb2tlLXdpZHRoPSIxLjQiLz48ZyBmaWxsPSJub25lIiBzdHJva2U9IiNmZmYzYzYiIHN0cm9rZS13aWR0"
    b"aD0iMS4xNSI+PHBhdGggZD0iTTI0IDIxIFExNCAzMiAxMyA0NyBNMzQgMjMgUTI0IDM1IDIyIDQ5IE0xMCAzMSBRMjUgMjcg"
    b"MzggMzUgTTYgNDAgUTIwIDM2IDM0IDQzIi8+PC9nPjxwYXRoIGQ9Ik01MSAxNiBDNDQgMiAyOCAxIDE3IDEwIEwxNSA1IEwx"
    b"MSAxOSBMMjUgMTUgTDIxIDEyIEMzMiA1IDQzIDggNTEgMTZaIiBmaWxsPSJ1cmwoI2JsdWUpIiBzdHJva2U9IiNmZmYiIHN0"
    b"cm9rZS13aWR0aD0iLjgiLz48cGF0aCBkPSJNMTUgNTEgQzIzIDYzIDM5IDY1IDQ5IDU0IEw1MiA1OSBMNTYgNDQgTDQxIDQ4"
    b"IEw0NSA1MSBDMzUgNTkgMjQgNTggMTUgNTFaIiBmaWxsPSJ1cmwoI2JsdWUpIiBzdHJva2U9IiNmZmYiIHN0cm9rZS13aWR0"
    b"aD0iLjgiLz48L2c+PC9zdmc+Cg=="
)


def _prepare_asset(name, data):
    icon = Path(__file__).resolve().parent / name
    if icon.is_file() and icon.read_bytes() == data:
        return
    icon.parent.mkdir(parents=True, exist_ok=True)
    pending = None
    try:
        with tempfile.NamedTemporaryFile(dir=icon.parent, delete=False) as fp:
            pending = Path(fp.name)
            fp.write(data)
        os.replace(pending, icon)
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)


_prepare_asset("icons/subd_reverse_python_eac818a8c6dc.svg", _ICON_SVG)


_ACTIVE_REVIEW = None


# Screen strokes are display-only. Original exact NURBS stay in Alias for picking.
_SCREEN_HIGHLIGHTS = True
_EDGE_RGBA = (1., 204/255, 0., 1.)
_POLE_RGBA = (67/255, 1., 163/255, 1.)
_DEFAULT_STROKE_PX = 2.
_MAX_STROKE_PX = 6.
_DEFAULT_KEEP_ORIGINALS = True
_DEFAULT_DETECT_CREASES = True
_DEFAULT_SHOW_HIDDEN_LINES = False


def _stroke_argb(value):
    # Highlight opacity belongs to the overlay, not the Alias color swatch.
    result = 0xFF
    for channel in (value.r, value.g, value.b):
        result = (result << 8) | round(255 * max(0., min(1., channel)))
    return result


def _stroke_width(value):
    return max(0., min(float(value), _MAX_STROKE_PX))


def _screen_projector(rays, width, height):
    # Invert the near/far rectangles of three viewport rays. Interpolating
    # their bases at depth works for both parallel and perspective cameras.
    (o, f), (x, fx), (y, fy) = rays
    u, v, d = _vsub(x, o), _vsub(y, o), _vsub(f, o)
    normal = (u[1]*v[2]-u[2]*v[1], u[2]*v[0]-u[0]*v[2], u[0]*v[1]-u[1]*v[0])
    z = _vmul(normal, 1 / _dot(normal, d))
    uu, uv, vv = _dot(u, u), _dot(u, v), _dot(v, v)
    det = uu*vv-uv*uv
    bx = _vmul(_vsub(_vmul(u, vv), _vmul(v, uv)), 1/det)
    by = _vmul(_vsub(_vmul(v, uu), _vmul(u, uv)), 1/det)
    sx, sy = _dot(bx, _vsub(fx, f))-1, _dot(by, _vsub(fy, f))-1

    # Fold the depth correction into the two basis vectors once per frame.
    ax, ay = (_vsub(b, _vmul(z, _dot(b, d))) for b in (bx, by))
    def project(point):
        delta = _vsub(point, o)
        t = _dot(z, delta)
        if not 0 <= t <= 1:
            return None
        return (width*_dot(ax, delta)/(1+sx*t), height*(1-_dot(ay, delta)/(1+sy*t)))
    def xyz(point):
        delta = _vsub(point, o)
        t = _dot(z, delta)
        if 0 <= t <= 1:
            w = 1+sx*t
            return width*_dot(ax, delta)/w, height*(1-_dot(ay, delta)/(1+sy*t)), t/w
    project.raw_depth = lambda p: _dot(z, _vsub(p, o))
    project.xyz = xyz
    project.slope = sx
    project.bias = _length(z)*_length(u)/width*.35
    project.depth = lambda p: min(1., max(0., _dot(z, _vsub(p, o))))
    return project


def _ink_points(span, tolerance, depth=0):
    # Only the screen renderer consumes this cache. Bound the Bezier hull
    # against the endpoint chord, retaining the exact spans for picking.
    a, b = _xyz(span[0]), _xyz(span[-1])
    ab = _vsub(b, a)
    length = max(1e-30, _dot(ab, ab))
    if depth < 10:
        for cv in span[1:-1]:
            v = _vsub(_xyz(cv), a)
            t = min(1., max(0., _dot(v, ab)/length))
            if _distance(v, _vmul(ab, t)) > tolerance:
                for half in _split_span(span, .5):
                    yield from _ink_points(half, tolerance, depth+1)
                return
    yield b


def _shade_grid(data):
    # Display-only samples in world space, including each distinct knot span.
    grid, uk, vk, ud, vd, _ = data
    def samples(row, knots, degree):
        spans = _bezier_spans(row, knots, degree)
        result = [row[0]]
        steps = 1 if degree == 1 else (3 if len(spans) == 1 else 2)
        for span in spans:
            for k in range(1, steps):
                result.append(_split_span(span, k/steps)[0][-1])
            result.append(span[-1])
        return result
    rows = [samples(row, uk, ud) for row in grid]
    columns = [samples(col, vk, vd) for col in zip(*rows)]
    n = len(columns[0])
    points = tuple(_xyz(p) for col in columns for p in col)
    faces = tuple(face for i in range(len(columns)-1) for j in range(n-1)
                  for a in (i*n+j,) for face in ((a,a+1,a+n+1), (a,a+n+1,a+n)))
    return points, faces


def _hidden_interval(p, q, a, b, c, bias):
    # Clip a projected line against three half-planes and the depth plane.
    # z is post-projection depth, affine on both the triangle and the line.
    ax, ay, az = a
    bx, by, bz = b[0]-ax, b[1]-ay, b[2]-az
    cx, cy, cz = c[0]-ax, c[1]-ay, c[2]-az
    det = bx*cy-by*cx
    if abs(det) < 1e-8:
        return
    x, y = p[0]-ax, p[1]-ay
    u, v = (x*cy-y*cx)/det, (bx*y-by*x)/det
    x, y = q[0]-ax, q[1]-ay
    s, t = (x*cy-y*cx)/det, (bx*y-by*x)/det
    dp = p[2]-az-u*bz-v*cz-bias
    dq = q[2]-az-s*bz-t*cz-bias
    if dp <= 0 and dq <= 0:
        return
    lo, hi = 0., 1.
    for start, end in ((u,s), (v,t), (1-u-v,1-s-t), (dp,dq)):
        if start < 0:
            if end <= 0:
                return
            lo = max(lo, start/(start-end))
        elif end < 0:
            hi = min(hi, start/(start-end))
        if hi <= lo:
            return
    return lo, hi


def _clip_camera(points, depth, closed):
    # Sutherland-Hodgman against the near and far planes, in world space.
    # Inset intersections very slightly to survive projection roundoff.
    for limit, sign in ((0., 1), (1., -1)):
        if not points:
            break
        prev = points[-1] if closed else points[0]
        d = (depth(prev)-limit)*sign
        result = []
        for point in points:
            e = (depth(point)-limit)*sign
            if (d < 0) != (e < 0):
                t = (d-min(1e-10, max(d,e)))/(d-e)
                result.append(tuple(x+t*(y-x) for x,y in zip(prev, point)))
            if e >= 0:
                result.append(point)
            prev, d = point, e
        points = result
    return points


class _InkDepth:
    """Index the reviewed patches once per camera, never touching the DAG."""
    def __init__(self, grids, project, width, height):
        self.tiles = defaultdict(list)
        self.project = project.xyz
        self.depth = project.raw_depth
        self.width, self.height = width, height
        self.bias, self.slope = project.bias, project.slope
        for owner, (points, faces) in grids:
            verts = [self.project(p) for p in points]
            if None in verts:
                clipped = []
                for face in faces:
                    if all(verts[i] for i in face):
                        clipped.append(face)
                        continue
                    poly = _clip_camera([points[i] for i in face], self.depth, True)
                    first = len(verts)
                    verts.extend(self.project(p) for p in poly)
                    clipped.extend((first, j, j+1) for j in range(first+1, len(verts)-1))
                faces = clipped
            valid = [p for p in verts if p]
            if len(valid) < 3:
                continue
            xs, ys, zs = zip(*valid)
            box = min(xs), min(ys), max(xs), max(ys), min(zs)
            entry = owner, box, verts, faces
            for tile in self.cells(*box[:4]):
                self.tiles[tile].append(entry)

    def cells(self, left, top, right, bottom):
        for i in range(max(0, int(left//80)), min(self.width//80, int(right//80))+1):
            for j in range(max(0, int(top//80)), min(self.height//80, int(bottom//80))+1):
                yield i, j

    def candidates(self, points, owners):
        xs, ys, zs = zip(*points)
        left, right, top, bottom, far = min(xs), max(xs), min(ys), max(ys), max(zs)
        found = {}
        for tile in self.cells(left, top, right, bottom):
            for owner, box, verts, faces in self.tiles.get(tile, ()):
                if owner in owners:
                    continue
                l, t, r, b, near = box
                if near < far and l <= right and t <= bottom and r >= left and b >= top:
                    found[id(verts)] = box, verts, faces
        return list(found.values())

    def visible(self, p, q, candidates):
        x, y, z = p
        dx, dy = q[0]-x, q[1]-y
        left, right = sorted((x, q[0]))
        top, bottom = sorted((y, q[1]))
        far = max(z, q[2])
        # Scale the subpixel offset by reciprocal perspective magnification.
        bias = self.bias * (1-self.slope*far)
        far -= bias
        hidden = []
        for (l, t, r, b, near), verts, faces in candidates:
            if near >= far or l > right or t > bottom or r < left or b < top:
                continue
            for i, j, k in faces:
                a, h, c = verts[i], verts[j], verts[k]
                if not (a and h and c):
                    continue
                if (min(a[2],h[2],c[2]) >= far or min(a[0],h[0],c[0]) > right
                        or max(a[0],h[0],c[0]) < left or min(a[1],h[1],c[1]) > bottom
                        or max(a[1],h[1],c[1]) < top):
                    continue
                interval = _hidden_interval(p, q, a, h, c, bias)
                if interval:
                    if interval == (0., 1.):
                        return
                    hidden.append(interval)
        start = 0.
        for lo, hi in sorted(hidden):
            if lo > start+1e-7:
                yield (x+dx*start, y+dy*start), (x+dx*lo, y+dy*lo)
            start = max(start, hi)
        if start < 1-1e-7:
            yield (x+dx*start, y+dy*start), q[:2]

    def paths(self, curve, owners):
        points = [self.project(point) for point in curve]
        if None in points:
            for a, b in zip(curve, curve[1:]):
                pair = _clip_camera([a, b], self.depth, False)
                if len(pair) == 2:
                    p, q = map(self.project, pair)
                    if p and q:
                        for start, end in self.visible(p, q, self.candidates([p, q], owners)):
                            yield [*start, *end]
            return
        candidates = self.candidates(points, owners)
        if not candidates:
            yield [v for p in points for v in p[:2]]
            return
        last, path = None, []
        for current in points:
            if last and current:
                for a, b in self.visible(last, current, candidates):
                    if path and tuple(path[-2:]) != a:
                        yield path
                        path = []
                    if not path:
                        path.extend(a)
                    path.extend(b)
            elif path:
                yield path
                path = []
            last = current
        if path:
            yield path


class _StrokeWindow:
    """Owned, click-through Win32 window. No native callbacks or focus changes."""
    def __init__(self):
        import ctypes as c
        from ctypes import wintypes as w
        self.c, self.w = c, w
        self.owner = alias_api.get_main_window_id()
        self.hwnd = self.token = None
        self.buffer = None
        self.occluders = None
        self.key = None
        self.paths = None
        self.tolerance = math.inf
        self.user = c.WinDLL("user32", use_last_error=True)
        self.gdi = c.WinDLL("gdi32", use_last_error=True)
        self.gp = c.WinDLL("gdiplus")
        ptr, num = c.c_void_p, c.c_int
        for lib, specs in (
            (self.user, {"CreateWindowExW": (ptr, num, c.c_wchar_p, c.c_wchar_p, num,
                          num, num, num, num, ptr, ptr, ptr, ptr),
                         "GetClientRect": (num, ptr, ptr), "ClientToScreen": (num, ptr, ptr),
                         "IsIconic": (num, ptr), "IsWindowVisible": (num, ptr),
                         "ShowWindow": (num, ptr, num), "DestroyWindow": (num, ptr),
                         "GetWindow": (ptr, ptr, num), "SetWindowPos": (num, ptr, ptr, num, num, num, num, num),
                         "UpdateLayeredWindow": (num, ptr, ptr, ptr, ptr, ptr, ptr, num, ptr, num)}),
            (self.gdi, {"CreateCompatibleDC": (ptr, ptr), "DeleteDC": (num, ptr),
                        "CreateDIBSection": (ptr, ptr, ptr, num, ptr, ptr, num),
                        "SelectObject": (ptr, ptr, ptr), "DeleteObject": (num, ptr)}),
            (self.gp, {"GdiplusStartup": (num, ptr, ptr, ptr), "GdiplusShutdown": (None, ptr),
                       "GdipCreateBitmapFromScan0": (num, num, num, num, num, ptr, ptr),
                       "GdipGetImageGraphicsContext": (num, ptr, ptr),
                       "GdipSetSmoothingMode": (num, ptr, num),
                       "GdipCreatePen1": (num, c.c_uint, c.c_float, num, ptr),
                       "GdipDrawLines": (num, ptr, ptr, ptr, num),
                       "GdipDeletePen": (num, ptr), "GdipDeleteGraphics": (num, ptr),
                       "GdipDisposeImage": (num, ptr)})):
            for name, (result, *args) in specs.items():
                func = getattr(lib, name)
                func.restype, func.argtypes = result, args
        token = ptr()
        startup = (ptr*4)(1, None, None, None)
        self.check(self.gp.GdiplusStartup(c.byref(token), startup, None))
        self.token = token

    @staticmethod
    def check(status):
        if status:
            raise RuntimeError("Stroke drawing failed: %s" % status)

    def free_buffer(self):
        if self.buffer:
            _, dc, bitmap, old, _ = self.buffer
            self.buffer = None
            self.gdi.SelectObject(dc, old)
            self.gdi.DeleteObject(bitmap)
            self.gdi.DeleteDC(dc)

    def surface(self, width, height):
        c, gdi = self.c, self.gdi
        if self.buffer and self.buffer[0] != (width, height):
            self.free_buffer()
        if not self.buffer:
            bits = c.c_void_p()
            header = (c.c_int32*10)(40, width, -height, 0x200001)
            dc = gdi.CreateCompatibleDC(None)
            if not dc:
                raise c.WinError()
            bitmap = gdi.CreateDIBSection(dc, header, 0, c.byref(bits), None, 0)
            old = gdi.SelectObject(dc, bitmap) if bitmap and bits.value else None
            if not old:
                error = c.WinError()
                if bitmap:
                    gdi.DeleteObject(bitmap)
                gdi.DeleteDC(dc)
                raise error
            self.buffer = (width, height), dc, bitmap, old, bits
        return self.buffer[1], self.buffer[-1]

    def close(self):
        self.free_buffer()
        if self.hwnd:
            self.user.ShowWindow(self.hwnd, 0)
            self.user.DestroyWindow(self.hwnd)
            self.hwnd = None
        if self.token:
            self.gp.GdiplusShutdown(self.token)
            self.token = None

    def hide(self):
        if self.hwnd and self.user.IsWindowVisible(self.hwnd):
            self.user.ShowWindow(self.hwnd, 0)

    def update(self, spans):
        if self.stroke_width <= 0:
            self.hide()
            return
        c, w, user = self.c, self.w, self.user
        rect = w.RECT()
        view = alias_api.current_window()
        status, size = view.get_resolution() if view else (1, None)
        if (status or not user.GetClientRect(self.owner, c.byref(rect))
                or user.IsIconic(self.owner) or not user.IsWindowVisible(self.owner)
                or size.width != rect.right or not 0 <= rect.bottom-size.height <= 320
                or size.height < rect.bottom*.65 or min(size.width, size.height) < 64
                or size.width*size.height > 20000000):
            self.hide()
            self.key = None
            return
        width, height = int(size.width), int(size.height)
        origin = w.POINT(0, rect.bottom-height)
        if not user.ClientToScreen(self.owner, c.byref(origin)):
            raise c.WinError()
        rays = []
        for x, y in ((0, 0), (width-1, 0), (0, height-1)):
            status, near, far = view.map_to_world_space(x, y)
            _require(status, "Cannot project preview")
            rays.append(tuple((p.x, p.y, p.z) for p in (near, far)))
        key = origin.x, origin.y, width, height, rays
        if self.key == key and self.hwnd and user.IsWindowVisible(self.hwnd):
            return
        if not self.hwnd:
            # WS_EX_LAYERED | TRANSPARENT | NOACTIVATE | TOOLWINDOW, WS_POPUP
            self.hwnd = user.CreateWindowExW(0x080800A0, "STATIC", "", 0x80000000,
                                            0, 0, 0, 0, self.owner, None, None, None)
            if not self.hwnd:
                raise c.WinError()
        project = _screen_projector(rays, width-1, height-1)
        # Reuse display paths across rotations. Rebuild on significant zoom-in.
        unit = _distance(rays[1][0], rays[0][0]) / (width-1)
        far_unit = _distance(rays[1][1], rays[0][1]) / (width-1)
        if abs(far_unit-unit) > unit*1e-6:
            unit += project.depth(self.center)*(far_unit-unit)
        if self.paths is None or self.tolerance > unit*.3:
            self.tolerance = unit*.15
            self.paths = {role: [(_xyz(s[0]), *_ink_points(s, self.tolerance)) for s in curves]
                          for role, curves in spans.items()}
        if not self.paint(origin, width, height, self.paths, project):
            self.hide()
            self.key = key
            return
        # Keep floating Alias panels above the overlay.
        above = user.GetWindow(self.owner, 3)
        if above != self.hwnd:
            user.SetWindowPos(self.hwnd, above, 0, 0, 0, 0, 0x213)
        if not user.IsWindowVisible(self.hwnd):
            user.ShowWindow(self.hwnd, 8)
        self.key = key

    def paint(self, origin, width, height, spans, project):
        c, w, gp = self.c, self.w, self.gp
        dc, bits = self.surface(width, height)
        image, graphics = c.c_void_p(), c.c_void_p()
        depth = (_InkDepth(self.occluders, project, width, height)
                 if self.occluders else None)
        bounds = [width, height, 0, 0]
        try:
            c.memset(bits, 0, width*height*4)
            self.check(gp.GdipCreateBitmapFromScan0(width, height, width*4, 0xE200B,
                                                   bits, c.byref(image)))
            self.check(gp.GdipGetImageGraphicsContext(image, c.byref(graphics)))
            self.check(gp.GdipSetSmoothingMode(graphics, 4))
            pad = max(3, math.ceil(self.stroke_width) + 1)
            for role in ("pole", "edge"):
                if not spans[role]:
                    continue
                color = self.colors[role]
                pen = c.c_void_p()
                self.check(gp.GdipCreatePen1(color, self.stroke_width, 2, c.byref(pen)))
                try:
                    for ix, curve in enumerate(spans[role]):
                        if depth:
                            for path in depth.paths(curve, self.owners[role][ix]):
                                self.stroke(graphics, pen, path, bounds, pad)
                            continue
                        path = []
                        for point in curve:
                            xy = project(point)
                            if xy is None:
                                if len(path) >= 4:
                                    self.stroke(graphics, pen, path, bounds, pad)
                                path = []
                            else:
                                path.extend(xy)
                        if len(path) >= 4:
                            self.stroke(graphics, pen, path, bounds, pad)
                finally:
                    gp.GdipDeletePen(pen)
            gp.GdipDeleteGraphics(graphics)
            graphics = None
            gp.GdipDisposeImage(image)
            image = None
            # Only transfer the visible ink rectangle to the compositor.
            left, top, right, bottom = bounds
            if left >= right or top >= bottom:
                return False
            dest = w.POINT(origin.x+left, origin.y+top)
            size, src = w.SIZE(right-left, bottom-top), w.POINT(left, top)
            blend = (c.c_ubyte*4)(0, 0, 255, 1)
            if not self.user.UpdateLayeredWindow(
                    self.hwnd, None, c.byref(dest), c.byref(size), dc, c.byref(src),
                    0, blend, 2):
                raise c.WinError()
            return True
        finally:
            if graphics:
                gp.GdipDeleteGraphics(graphics)
            if image:
                gp.GdipDisposeImage(image)

    def stroke(self, graphics, pen, path, bounds, pad):
        xs, ys = path[::2], path[1::2]
        width, height = self.buffer[0]
        x0, y0 = max(0, math.floor(min(xs))-pad), max(0, math.floor(min(ys))-pad)
        x1, y1 = min(width, math.ceil(max(xs))+pad), min(height, math.ceil(max(ys))+pad)
        if x0 >= x1 or y0 >= y1:
            return
        bounds[0], bounds[1] = min(bounds[0], x0), min(bounds[1], y0)
        bounds[2], bounds[3] = max(bounds[2], x1), max(bounds[3], y1)
        points = (self.c.c_float*len(path))(*path)
        self.check(self.gp.GdipDrawLines(graphics, pen, points, len(path)//2))


class _PreviewInk:
    def __init__(self, colors, stroke_width):
        self.spans = None
        self.window = _StrokeWindow()
        self.window.colors = colors.copy()
        self.window.stroke_width = stroke_width
        self.drawing = self.closed = False
        self.error = None

    def draw(self, message=None):
        if self.closed or self.drawing or self.spans is None:
            return
        self.drawing = True
        try:
            self.window.update(self.spans)
            self.error = None
        except Exception as exc:
            # A transient invalid camera must not disable the whole session.
            self.window.hide()
            self.window.key = None
            if self.error != str(exc):
                self.error = str(exc)
                alias_api.log_to_prompt("Subd Reverse: screen highlights unavailable: " + self.error)
        finally:
            self.drawing = False

    def recolor(self, colors):
        if not self.closed and colors != self.window.colors:
            self.window.colors = colors.copy()
            self.window.key = None
            self.draw()

    def resize_strokes(self, stroke_width):
        if not self.closed and stroke_width != self.window.stroke_width:
            self.window.stroke_width = stroke_width
            self.window.key = None
            self.draw()

    def sync(self, review, desired):
        if self.closed:
            return
        spans = {"pole": [], "edge": []}
        owners = {"pole": [], "edge": []}
        for key, role in desired.items():
            if role in spans:
                i, j = review.owners[key][0]
                edge = review.parts[i]["edges"][j]
                spans[role].extend(edge)
                owners[role].extend([frozenset(h for h, _ in review.owners[key])]*len(edge))
        self.window.owners = owners
        points = [_xyz(p) for curves in spans.values() for s in curves for p in s]
        self.spans = self.error = None
        if not points:
            self.window.hide()
            return
        self.window.center = tuple((min(axis)+max(axis))*.5 for axis in zip(*points))
        self.window.key = self.window.paths = None
        self.spans = spans
        self.draw()

    def close(self):
        self.closed = True
        self.spans = None
        self.window.close()


class _Markers:
    """Draw both roles on screen; only edge picking needs temporary DAG curves."""

    def __init__(self, review, ui):
        self.review = review
        self.hide_obscured = not ui.show_hidden_lines.value
        self.grids = None
        self.colors = {"edge": _stroke_argb(ui.edge_color.value),
                       "pole": _stroke_argb(ui.pole_color.value)}
        self.stroke_width = _stroke_width(ui.highlight_width.value)
        self.curves, self.keys = {}, {}
        self.orphan_curves = []
        self.ink = None
        self.use_ink = _SCREEN_HIGHLIGHTS and sys.platform == "win32"
        self.closing = self.cleaning = False
        self.pushed = False
        self.handlers = []

    def watch(self, callback):
        msg = alias_api.AlMessageType
        for event in (msg.PreStore, msg.PreRetrieve, msg.StageActive, msg.DeleteAll, msg.Quit):
            status, token = alias_api.add_message_handler(event, callback)
            _require(status, "Cannot protect preview")
            self.handlers.append((event, token))

    def hits(self, mode):
        lookup = self.keys if mode == "edge" else self.review.by_node
        return {lookup[n] for n in alias_api.get_pick_item_dag_nodes() if n in lookup}


    def recolor(self, role, value):
        self.colors[role] = _stroke_argb(value)
        if self.ink:
            self.ink.recolor(self.colors)

    def resize_strokes(self, value):
        self.stroke_width = _stroke_width(value)
        if self.ink:
            self.ink.resize_strokes(self.stroke_width)

    def add(self, key):
        review = self.review
        i, j = review.owners[key][0]
        edge = review.parts[i]["edges"][j]
        # Only share identical homogeneous endpoints. Joined patches may
        # have different weights, degrees or a small positional mismatch.
        nodes = []
        self.curves[key] = nodes
        start = 0
        for k in range(1, len(edge)+1):
            if (k == len(edge) or len(edge[k]) != len(edge[k-1])
                    or edge[k][0] != edge[k-1][-1]):
                self.add_piece(key, nodes, edge[start:k])
                start = k

    def add_piece(self, key, nodes, edge):
        degree = len(edge[0])-1
        points = [alias_api.ControlPoint(*_xyz(edge[0][0]), edge[0][0][3])]
        for span in edge:
            points.extend(alias_api.ControlPoint(*_xyz(p), p[3]) for p in span[1:])
        knots = [0.] + [float(i) for i in range(1, len(edge)) for _ in range(degree)] + [float(len(edge))]
        curve = alias_api.AlCurve()
        self.orphan_curves.append(curve)
        _require(curve.create(degree, alias_api.AlCurveFormType.Open, len(knots), knots,
                              len(points), points, [1]*len(points)), "Cannot create preview curve")
        node = alias_api.AlCurveNode()
        nodes.append(node)
        _require(node.create(curve), "Cannot display preview curve")
        self.orphan_curves.pop()
        self.keys[node] = key
        # Alias stores these switches on the curve geometry, not the DAG node.
        # Fresh curves can inherit the user's creation display settings.
        geometry = node.curve()
        modes = alias_api.AlDisplayModeType
        for flag in (modes.GeomCVs, modes.GeomHull, modes.GeomEditPoints, modes.GeomKeyPoints):
            if geometry.is_display_mode_set(flag):
                _require(geometry.set_display_mode(flag, False), "Cannot hide preview curve controls")

    def set_occlusion(self, enabled, redraw=True):
        self.hide_obscured = enabled
        if not self.ink or self.closing:
            return
        if enabled and self.grids is None:
            grids = []
            for i, part in enumerate(self.review.parts):
                for src in _source_parts(part):
                    try:
                        grids.append((i, _shade_grid(self.review.geometry.surfaces[src["node"]])))
                    except (ValueError, RuntimeError) as exc:
                        print("Subd Reverse: skipped preview occluder:", exc)
            self.grids = grids
        window = self.ink.window
        window.occluders = self.grids if enabled else None
        window.key = None
        if redraw:
            self.ink.draw()

    def sync(self, mode, progress=None):
        r = self.review
        desired = {r.edge_keys[i, j]: "pole" for i in r.poles for j in range(4)}
        desired.update(dict.fromkeys(r.edges, "edge"))
        # Pole picking uses the source surfaces. Leave the construction layer
        # alone and track only the nodes we created for native edge picking.
        pick_keys = r.shared if mode == "edge" else ()
        for key in list(self.curves):
            if key not in pick_keys:
                self.remove(key)
        for ix, key in enumerate(pick_keys):
            if progress and ix % 16 == 0:
                progress(67+32*ix/len(pick_keys))
            if key not in self.curves:
                self.add(key)
        if self.use_ink:
            try:
                if self.ink is None:
                    self.ink = _PreviewInk(self.colors, self.stroke_width)
                    self.set_occlusion(self.hide_obscured, redraw=False)
                    event = alias_api.AlMessageType.PreRefresh
                    status, token = alias_api.add_message_handler(event, self.ink.draw)
                    _require(status, "Cannot follow Alias viewport")
                    self.handlers.append((event, token))
                self.ink.sync(r, desired)
            except Exception as exc:
                raise RuntimeError("Cannot start screen highlights: " + str(exc)) from exc
        alias_api.redraw_screen()

    def remove(self, key):
        nodes = self.curves[key]
        errors = []
        for node in nodes[:]:
            try:
                _delete_if_valid(node, "Cannot remove preview curve")
            except Exception as exc:
                errors.append(str(exc))
                continue
            self.keys.pop(node, None)
            nodes.remove(node)
        if not nodes:
            del self.curves[key]
        if errors:
            raise RuntimeError("; ".join(errors))

    def close(self, restore_picks=True):
        if self.cleaning:
            return
        self.closing = True
        self.cleaning = True
        errors = []
        def attempt(action, *args):
            try:
                action(*args)
                return True
            except Exception as exc:
                errors.append(str(exc))
                return False
        try:
            for event, token in reversed(self.handlers[:]):
                if attempt(lambda: _require(alias_api.remove_message_handler(event, token), "Cannot detach preview")):
                    self.handlers.remove((event, token))
            if self.ink and attempt(self.ink.close):
                self.ink = None
            for key in list(self.curves):
                attempt(self.remove, key)
            for curve in self.orphan_curves[:]:
                if attempt(_delete_if_valid, curve, "Cannot remove orphaned preview curve"):
                    self.orphan_curves.remove(curve)
            if self.pushed and restore_picks and attempt(
                    lambda: _require(alias_api.pop_pick_list(), "Cannot restore Alias pick list")):
                self.pushed = False
            attempt(alias_api.redraw_screen)
        finally:
            self.cleaning = False
        if errors:
            raise RuntimeError("; ".join(errors))


def _remove_originals(review, outputs, context):
    # Deletion is restricted to the captured surface nodes in a complete batch.
    sources = list(review.nodes)
    if review.geometry.budget_exhausted:
        return True, "Originals kept (NURBS work budget reached)"
    if (not context["complete"] or context["skipped"] or not sources
            or len(sources) != len(set(sources))
            or set(sources) != set(context["source_nodes"])
            or not outputs or len(outputs) != len(context["cages"])):
        return True, "Originals kept (incomplete conversion)"
    if any(review.geometry.surfaces[node][-1] for node in sources):
        return True, "Originals kept (trimmed inputs require manual review)"
    for obj, cage in zip(outputs, context["cages"]):
        if not alias_api.al_is_valid(obj):
            return True, "Originals kept (output unavailable)"
        result = obj.subdiv_node()
        if (not alias_api.al_is_valid(result) or result.name != cage["name"]
                or obj.number_of_faces() != len(cage["faces"])
                or obj.number_of_vertices() != len(cage["vertices"])):
            return True, "Originals kept (output unavailable or changed)"
    for node in sources:
        if (not alias_api.al_is_valid(node)
                or node.type() != alias_api.AlObjectType.SurfaceNodeType
                or node.is_instanced() or node.is_ancestor_an_instance()
                or node.is_display_mode_set(alias_api.AlDisplayModeType.Template)
                or alias_api.has_history(node)):
            return True, "Originals kept (invalid, templated, instanced or history-linked input)"
        parent = node.parent_node()
        while parent is not None:
            if parent.as_subdiv_ptr() is not None or parent.is_instanced() or parent.is_instance_node():
                return True, "Originals kept (SubD or instance parent)"
            parent = parent.parent_node()
    # Delete only surface leaves, never a parent that may contain unrelated data.
    # Alias only promises an aggregate status, so never retry a failed batch.
    try:
        status = alias_api.delete_all(sources)
    except Exception as exc:
        status = exc
    try:
        remaining = sum(bool(alias_api.al_is_valid(n)) for n in sources)
    except Exception:
        return False, "Original removal could not be verified. Generated SubD kept."
    if remaining == len(sources):
        return True, "Originals kept (Alias could not remove the input)"
    if status != alias_api.AlStatusCode.Success or remaining:
        return False, "Check original removal: %d/%d surfaces remain" % (remaining, len(sources))
    return False, "Removed %d original surfaces" % len(sources)


class _ViewportSpace:
    """Handle bare Space on the active Alias viewport's own UI thread."""
    def __init__(self):
        import ctypes as c
        from ctypes import wintypes as w
        self.c, self.w = c, w
        self.user = u = c.WinDLL("user32", use_last_error=True)
        self.owner = alias_api.get_main_window_id()
        self.tool = None
        self.down = False
        self.top = None
        self.pending = None
        proc = c.WINFUNCTYPE(c.c_ssize_t, c.c_int, c.c_size_t, c.c_ssize_t)
        self.callback = proc(self.on_key)
        u.SetWindowsHookExW.argtypes = (c.c_int, proc, w.HINSTANCE, w.DWORD)
        u.SetWindowsHookExW.restype = w.HANDLE
        u.UnhookWindowsHookEx.argtypes = (w.HANDLE,)
        u.CallNextHookEx.argtypes = (w.HANDLE, c.c_int, c.c_size_t, c.c_ssize_t)
        u.CallNextHookEx.restype = c.c_ssize_t
        u.GetFocus.restype = u.GetForegroundWindow.restype = w.HWND
        u.GetKeyState.restype = c.c_short
        u.GetClientRect.argtypes = (w.HWND, c.POINTER(w.RECT))
        u.ScreenToClient.argtypes = (w.HWND, c.POINTER(w.POINT))
        u.WindowFromPoint.argtypes = (w.POINT,)
        u.WindowFromPoint.restype = w.HWND
        u.GetWindowThreadProcessId.argtypes = (w.HWND, c.c_void_p)
        thread = u.GetWindowThreadProcessId(self.owner, None)
        if not thread or thread != c.WinDLL("kernel32").GetCurrentThreadId():
            raise RuntimeError("Alias viewport thread unavailable")
        self.handle = u.SetWindowsHookExW(2, self.callback, None, thread)
        if not self.handle:
            raise c.WinError(c.get_last_error())

    def refresh_bounds(self):
        rect = self.w.RECT()
        self.top = None
        view = alias_api.current_window()
        if not view or not self.user.GetClientRect(self.owner, self.c.byref(rect)):
            return
        status, size = view.get_resolution()
        if (not status and size.width == rect.right and 0 <= rect.bottom-size.height <= 320
                and size.height >= rect.bottom*.65):
            self.top = rect.bottom-int(size.height)

    def in_view(self):
        c, u, w = self.c, self.user, self.w
        if u.GetForegroundWindow() != self.owner or u.GetFocus() != self.owner:
            return False
        point, rect = w.POINT(), w.RECT()
        if not (u.GetCursorPos(c.byref(point)) and u.WindowFromPoint(point) == self.owner
                and u.ScreenToClient(self.owner, c.byref(point))
                and u.GetClientRect(self.owner, c.byref(rect))):
            return False
        return self.top is not None and 0 <= point.x < rect.right and self.top <= point.y < rect.bottom

    def on_key(self, code, key, flags):
        u = self.user
        if code == 0 and key == 0x20 and self.tool is not None:
            try:
                if flags & (1 << 31):
                    if self.down:
                        self.down = False
                        return 1
                elif flags & (1 << 30):
                    if self.down:
                        return 1
                elif (not any(u.GetKeyState(k) < 0 for k in (16, 17, 18, 91, 92))
                      and self.in_view()):
                    self.down = True
                    tool = self.tool
                    if self.pending is None and not tool.busy and not tool.drag:
                        self.pending = object()
                        alias_api.add_task(self.dispatch, self.pending, tool.markers)
                    return 1
            except Exception as exc:
                self.pending = None
                self.down = False
                print("Subd Reverse Space:", exc)
        return u.CallNextHookEx(None, code, key, flags)

    def dispatch(self, token, markers):
        if self.pending is not token:
            return
        self.pending = None
        tool = self.tool
        if (tool and tool.markers is markers and not tool.busy and not tool.drag
                and self.user.GetFocus() == self.owner and self.user.GetForegroundWindow() == self.owner):
            self.refresh_bounds()
            if self.top is not None and self.in_view():
                tool.confirm()

    def close(self):
        self.tool = self.pending = None
        self.down = False
        return self.user.UnhookWindowsHookEx(self.handle)


_VIEWPORT_SPACE = None


def _stop_space():
    global _VIEWPORT_SPACE
    if _VIEWPORT_SPACE is not None and _VIEWPORT_SPACE.close():
        _VIEWPORT_SPACE = None


def _start_space(tool):
    global _VIEWPORT_SPACE
    if sys.platform != "win32":
        return
    try:
        if _VIEWPORT_SPACE is None:
            _VIEWPORT_SPACE = _ViewportSpace()
        _VIEWPORT_SPACE.refresh_bounds()
        _VIEWPORT_SPACE.tool = tool
    except Exception as exc:
        print("Subd Reverse viewport Space unavailable:", exc)


@plugin_exit
def _end_review():
    try:
        _stop_space()
    finally:
        if _ACTIVE_REVIEW is not None:
            _ACTIVE_REVIEW.stop()


@continuous_tool(
    manipulates_pick_list=True,
    menu=palette.SUBDIVISION,
    menu_title="Subd Reverse",
    attribute_string="Sd Rev",
    icon="icons/subd_reverse_python_eac818a8c6dc.svg",
)
class SubDReverseTool:
    """选择物体或曲面，按空格预览并确认生成。"""

    editor: SubDReverseEditor

    merge_button = go_button("Merge Edge")
    pole_button = go_button("Pole Face")
    accept_button = go_button("Accept", is_default=True)
    markers = drag = box = mode = None
    busy = False
    scratch_pushed = False

    def status(self, text):
        alias_api.log_to_prompt("Subd Reverse: " + text)

    def hint(self):
        self.update_panel()
        r = self.markers.review
        if self.markers.ink and self.markers.ink.error:
            self.status("Screen highlights unavailable: " + self.markers.ink.error)
            return
        label = {"edge": "Merge Edge", "pole": "Pole Face", None: "Preview"}[self.mode]
        if self.mode == "edge":
            label += " (click again to clear seams)"
        if not self.panel.controls.keep_originals.value:
            label += " | Delete originals after success"
        self.status("%s | %d seams, %d pole patches | %sAccept: Space" % (
            label, len(r.edges), len(r.poles),
            "Left toggle, middle add, right remove. " if self.mode else ""))

    @tool_init
    def start(self):
        self.panel = self.editor
        _start_space(self)
        self._editing_enabled = None
        self._active = True
        self.update_panel()
        if not self.markers:
            self.status("Select surfaces or objects. Preview: Space or Update")

    def update_panel(self):
        r = self.markers.review if self.markers else None
        ui = self.panel.controls
        ui.undo_all_btn.enabled = r is not None and r.snapshot() != r.defaults
        editing = r is not None and not self.markers.closing
        if self._active and self._editing_enabled != editing:
            self.merge_button.enabled = editing
            self.pole_button.enabled = editing
            self._editing_enabled = editing

    def preview(self):
        global _ACTIVE_REVIEW
        if self.busy or self.drag:
            return
        old = self.markers.review if self.markers else None
        try:
            self.restore_scratch_picks()
            # A mixed box selection still processes its NURBS sources.
            nodes = old.nodes if old else _selected_surface_nodes(lambda: None)
        except Exception as exc:
            self.status(str(exc))
            return
        if not nodes:
            self.status("Select surfaces or objects, then Preview.")
            return
        mode = self.mode
        self.busy = True
        try:
            with self.panel.progress_bar("Subd Reverse - Preview", max_counter=100,
                                         cancelable=True) as bar:
                progress = _Progress(bar)
                if not all(alias_api.al_is_valid(n) for n in nodes):
                    raise ValueError("Source no longer available. Select surfaces again.")
                review = _Review(nodes, progress)
                reset_edits = False
                if old:
                    if review.signature() == old.signature():
                        review.edges, review.poles = old.edges.copy(), old.poles.copy()
                    else:
                        reset_edits = True
                if _ACTIVE_REVIEW is not None:
                    _ACTIVE_REVIEW.release_review()
                self.markers = _Markers(review, self.panel.controls)
                _ACTIVE_REVIEW = self
                self.markers.watch(self.scene_change)
                _require(alias_api.push_pick_list(1), "Cannot preserve picks")
                self.markers.pushed = True
                # Clear a copy of the actual picks, then repaint both selected
                # and unselected geometry. Keep the original for cleanup.
                _require(alias_api.clear_pick_list(), "Cannot clear picks for preview")
                self.mode = mode
                self.markers.sync(mode, progress)
                progress(100)
            self.hint()
            if reset_edits:
                self.status("Source changed. Automatic preview rebuilt; manual edits reset.")
        except Exception as exc:
            if self.markers and self.markers.review is not old:
                try:
                    self.release_review()
                except Exception as cleanup:
                    print("Subd Reverse preview cleanup:", cleanup)
            self.status(str(exc))
        finally:
            self.busy = False
            self.update_panel()

    def scene_change(self, message):
        try:
            self.release_review()
        except Exception as exc:
            self.status("Preview cleanup: " + str(exc))

    @tool_cleanup
    def suspend(self):
        self._active = False
        _stop_space()
        self.pause()

    def pause(self):
        self.box = self.drag = None

    @tool_post_cleanup
    def stop(self):
        self._active = False
        try:
            _stop_space()
        finally:
            self.scene_change(None)

    def release_review(self):
        global _ACTIVE_REVIEW
        if self.markers and self.markers.cleaning:
            return
        self.pause()
        self.mode = None
        failure = None
        try:
            self.restore_scratch_picks()
        except Exception as exc:
            failure = exc
        if self.markers:
            try:
                self.markers.close(restore_picks=failure is None)
            except Exception as exc:
                failure = RuntimeError(str(failure) + " | " + str(exc)) if failure else exc
            else:
                self.markers = None
        if _ACTIVE_REVIEW is self:
            if not self.markers and failure is None:
                _ACTIVE_REVIEW = None
            self.update_panel()
        if failure is not None:
            raise failure

    def restore_scratch_picks(self):
        if self.scratch_pushed:
            _require(alias_api.pop_pick_list(), "Cannot restore temporary selection")
            self.scratch_pushed = False

    @contextmanager
    def scratch_picks(self):
        self.restore_scratch_picks()
        _require(alias_api.push_pick_list(0), "Cannot preserve selection")
        self.scratch_pushed = True
        try:
            yield
        finally:
            self.restore_scratch_picks()

    def pick_input(self, event):
        x, y, op = self.drag
        with self.scratch_picks():
            if self.box is None:
                alias_api.AlToolPick.pick_single_click(x, y, pick_mask=self.pick_mask)
            else:
                self.box.finish(event.x, event.y)
            hits = {n for n in alias_api.get_pick_item_dag_nodes()
                    if n.type() in (alias_api.AlObjectType.SurfaceNodeType,
                                    alias_api.AlObjectType.GroupNodeType)}
        selected = set(alias_api.get_pick_item_dag_nodes())
        changed = []
        try:
            for node in hits:
                if node in selected and op != "add":
                    _require(alias_api.remove_pick_item(node), "Cannot remove pick")
                    changed.append((alias_api.add_pick_item, node))
                elif node not in selected and op != "remove":
                    _require(alias_api.add_pick_item(node), "Cannot add pick")
                    changed.append((alias_api.remove_pick_item, node))
        except Exception:
            for restore, node in reversed(changed):
                try:
                    _require(restore(node), "Cannot restore pick")
                except Exception as exc:
                    print("Subd Reverse:", exc)
            raise
        self.status("Select surfaces or objects. Preview: Space")


    @merge_button.clicked
    def edit_edges(self):
        if (self.mode == "edge" and self.markers and not self.markers.closing
                and not self.busy and not self.drag):
            r = self.markers.review
            r.edges.clear()
            r.prepared = None
        self.switch("edge")

    @pole_button.clicked
    def edit_faces(self):
        self.switch("pole")

    def switch(self, mode):
        if self.busy or not self.markers or self.markers.closing:
            return
        self.pause()
        self.mode = mode
        try:
            self.markers.sync(mode)
            self.hint()
        except Exception as exc:
            self.scene_change(None)
            self.status(str(exc))

    @on_mouse_pressed
    def press(self, event):
        if (self.busy or (self.markers and (not self.mode or self.markers.closing
                or not self.markers.pushed)) or event.modifiers & Modifier.Alt
                or (event.modifiers & Modifier.Shift and event.modifiers & Modifier.Control)):
            return
        op = "toggle"
        if event.button == MouseButton.Right or event.modifiers & Modifier.Control:
            op = "remove"
        elif event.button == MouseButton.Middle or event.modifiers & Modifier.Shift:
            op = "add"
        mask = alias_api.get_pick_mask()
        self.pick_mask = (alias_api.AlToolPick.PickMask.Root if not self.markers
                          and mask & alias_api.kMaskRoot and not mask & alias_api.kMaskLeaf
                          else alias_api.AlToolPick.PickMask.Leaf)
        self.drag = event.x, event.y, op

    @on_mouse_move
    def move(self, event):
        try:
            self.move_box(event)
        except Exception as exc:
            self.pause()
            self.status(str(exc))

    def move_box(self, event):
        if not self.drag:
            return
        x, y, _ = self.drag
        if self.box is None:
            if max(abs(event.x-x), abs(event.y-y)) < 4:
                return
            self.box = alias_api.AlToolPick()
            self.box.init(x, y, pick_mask=self.pick_mask)
        self.box.move(event.x, event.y)

    @on_mouse_released
    def release(self, event):
        if not self.drag:
            return
        try:
            self.move_box(event)
            if not self.markers:
                self.pick_input(event)
                return
            x, y, op = self.drag
            mask = alias_api.AlToolPick.PickMask.Leaf
            with self.scratch_picks():
                if self.box is not None:
                    self.box.finish(event.x, event.y)
                    hits = self.markers.hits(self.mode)
                else:
                    alias_api.AlToolPick.pick_single_click(x, y, pick_mask=mask)
                    hits = self.markers.hits(self.mode)
                    if not hits:
                        _require(alias_api.clear_pick_list(), "Cannot reset temporary picks")
                        alias_api.AlToolPick.pick_box(x-3, y-3, x+3, y+3, pick_mask=mask)
                        hits = self.markers.hits(self.mode)
                    if self.markers.review.ambiguous(self.mode, hits):
                        self.status("Several candidates. Zoom in or drag a box.")
                        return
            if not hits:
                self.status("No matching selection. Zoom in or drag a box.")
                return
            self.markers.review.edit(self.mode, hits, op)
            try:
                self.markers.sync(self.mode)
            except Exception:
                self.scene_change(None)
                raise
            self.hint()
        except Exception as exc:
            self.status(str(exc))
        finally:
            self.pause()
            try:
                alias_api.redraw_screen()
            except Exception as exc:
                print("Subd Reverse selection redraw:", exc)

    @accept_button.clicked
    def confirm(self):
        if self.busy or self.drag:
            return
        if self.markers and self.markers.closing:
            self.scene_change(None)
            return
        if not self.markers:
            self.preview()
            return
        review = self.markers.review
        self.busy = True
        try:
            if not all(alias_api.al_is_valid(n) for n in review.nodes):
                self.release_review()
                self.status("Source changed. Select the surfaces again.")
                alias_api.ops.execute(alias_api.ops.Actions.Nothing)
                return
            with self.panel.progress_bar("Subd Reverse - Check preview", max_counter=100,
                                          cancelable=True) as bar:
                progress = _Progress(bar)
                for i, part in enumerate(review.parts):
                    if i % 16 == 0:
                        progress(80*i/len(review.parts))
                    for src in _source_parts(part):
                        node = src["node"]
                        if _surface_data(node, bool(src.get("pair")), progress) != review.geometry.surfaces[node]:
                            self.release_review()
                            self.status("Source geometry changed. Restart Subd Reverse.")
                            alias_api.ops.execute(alias_api.ops.Actions.Nothing)
                            return
                review.prepared = review.resolve(progress)
                progress(100)
            if not self.markers:
                return
            self.release_review()
            summary = self.generate(review)
            self.update_panel()
            alias_api.ops.execute(alias_api.ops.Actions.Nothing)
            # Publish after Alias restores its own tool prompt.
            alias_api.add_task(alias_api.log_to_prompt, "Subd Reverse: " + summary)
        except Exception as exc:
            self.status(str(exc))
        finally:
            self.busy = False


    def generate(self, review):
        keep = bool(self.panel.controls.keep_originals.value)
        with self.panel.progress_bar("Subd Reverse - Esc to cancel", max_counter=100,
                                     cancelable=True) as bar:
            run(review=review,
                detect_creases=self.panel.controls.creases.value, check_deviation=True, progress=_Progress(bar))
        outputs = _LAST_RUN_CONTEXT.pop("outputs")
        removal = ""
        if not keep:
            try:
                _, removal = _remove_originals(review, outputs, _LAST_RUN_CONTEXT)
            except Exception as exc:
                removal = "Originals kept (removal preflight failed): " + str(exc)
        info = _LAST_RUN_CONTEXT["classification"]
        gap = info["midpoint_error_mm"]
        summary = "%.2f s | Max midpoint gap: %s" % (
            info["elapsed_seconds"], "%.5g mm" % gap if gap is not None else "unverified")
        if removal:
            summary += " | " + removal
        if info["curve_budget_exhausted"]:
            summary += " | NURBS verification budget reached"
        if info["skipped_surface_count"]:
            name, reason = _LAST_RUN_CONTEXT["skipped"][0]
            summary += " | Skipped %d (%s: %s)" % (info["skipped_surface_count"], name, reason)
        if info["trimmed_pairs"]:
            summary += " | Check %d trimmed pairs" % info["trimmed_pairs"]
        remaining = info["inferred_face_kind_histogram"].get("unmerged_pole", 0)
        if remaining:
            summary += " | %d unmerged patches" % remaining
        return summary


@editor(tool=SubDReverseTool, title="Subd Reverse Control", use_default_buttons=False)
class SubDReverseEditor(EditorMixin):
    tool: SubDReverseTool

    @controls
    class GUI:
        editor: SubDReverseEditor

        keep_originals = checkbox("Keep originals", default=_DEFAULT_KEEP_ORIGINALS)
        creases = checkbox("Detect creases", default=_DEFAULT_DETECT_CREASES)

        show_hidden_lines = checkbox("Show hidden lines", default=_DEFAULT_SHOW_HIDDEN_LINES)
        edge_color = color_input("Merge Edge", default=_EDGE_RGBA, sym_name="edge_color_ffcc00")
        pole_color = color_input("Pole Face", default=_POLE_RGBA)
        highlight_width = double_slider("Highlight Width (px)", default=_DEFAULT_STROKE_PX,
                                        min=0., max=_MAX_STROKE_PX, precision=2,
                                        sym_name="highlight_width_6px")

        reset_btn = action_button("Reset")
        refresh_btn = action_button("Update")
        undo_all_btn = action_button("Undo All")
        _next = next_button()

        def active_tool(self):
            tool = self.editor.tool
            if self.editor.is_open and tool and not tool.busy and not tool.drag:
                return tool

        @reset_btn.on_change
        def reset_options(self):
            ui = self.editor.controls
            ui.keep_originals.value = _DEFAULT_KEEP_ORIGINALS
            ui.creases.value = _DEFAULT_DETECT_CREASES
            ui.show_hidden_lines.value = _DEFAULT_SHOW_HIDDEN_LINES
            ui.highlight_width.value = _DEFAULT_STROKE_PX

            # Alias 2027.1 exposes the color proxy as read-only. The same
            # native RGB symbol is writable through AlEditor's triple setter.
            failed = []
            for swatch, rgba in ((ui.edge_color, _EDGE_RGBA), (ui.pole_color, _POLE_RGBA)):
                rgb = tuple(round(channel * 255) for channel in rgba[:3])
                try:
                    _require(swatch._handle._set_triple_sym(
                        swatch._sym_name, rgb), "Could not reset " + swatch.title)
                    expected = (0xFF << 24) | (rgb[0] << 16) | (rgb[1] << 8) | rgb[2]
                    if _stroke_argb(swatch.value) != expected:
                        failed.append(swatch.title)
                except (AttributeError, RuntimeError, TypeError, ValueError):
                    failed.append(swatch.title)

            if (tool := self.active_tool()) and (markers := tool.markers) and not markers.closing:
                markers.recolor("edge", ui.edge_color.value)
                markers.recolor("pole", ui.pole_color.value)
                markers.resize_strokes(ui.highlight_width.value)
                markers.set_occlusion(not ui.show_hidden_lines.value)
                tool.hint()
            if failed:
                alias_api.log_to_prompt("Subd Reverse: could not reset " + ", ".join(failed))

        @keep_originals.on_change
        def change_keep(self, value):
            if (tool := self.active_tool()) and tool.markers:
                tool.hint()

        @show_hidden_lines.on_change
        def change_occlusion(self, value):
            if (tool := self.active_tool()) and tool.markers:
                tool.markers.set_occlusion(not value)

        @edge_color.on_change
        def change_edge_color(self, value):
            if (tool := self.active_tool()) and tool.markers and not tool.markers.closing:
                tool.markers.recolor("edge", value)

        @pole_color.on_change
        def change_pole_color(self, value):
            if (tool := self.active_tool()) and tool.markers and not tool.markers.closing:
                tool.markers.recolor("pole", value)

        @highlight_width.on_change
        def change_highlight_width(self, value):
            if (tool := self.active_tool()) and tool.markers and not tool.markers.closing:
                tool.markers.resize_strokes(value)

        @refresh_btn.on_change
        def refresh(self):
            if tool := self.active_tool():
                tool.preview()

        @undo_all_btn.on_change
        def undo_all(self):
            if tool := self.active_tool():
                if tool.markers and not tool.markers.closing:
                    review = tool.markers.review
                    review.edges, review.poles = map(set, review.defaults)
                    review.prepared = None
                    tool.switch(tool.mode)


if __name__ == "__main__":
    run()
