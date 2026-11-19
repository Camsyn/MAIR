"""Render a run's E2E measurements as paired Markdown tables."""

from html import escape
from statistics import median


SIZES_AND_REFS = (
    ("binary_bytes", "Binary (B)"),
    ("text_bytes", "`.text` (B)"),
    ("static_check_refs", "Static check refs (count)"),
)
PERF_EVENTS = (
    ("instructions", "Instructions"),
    ("branches", "Branches"),
    ("branch_misses", "Branch misses"),
    ("cache_references", "Cache references"),
    ("cache_misses", "Cache misses"),
)


def _row(*cells):
    return "| " + " | ".join(cells) + " |"


def _change(baseline, mair, comparable):
    if not comparable or baseline in (0, None) or mair is None:
        return "N/A"
    return f"{(mair - baseline) / baseline:+.2%}"


def _count_row(label, values, comparable):
    cells = [f"{value:,}" if value is not None else "N/A" for value in values]
    return _row(label, *cells, _change(*values, comparable))


def _milliseconds(nanoseconds):
    return f"{nanoseconds / 1_000_000:,.7f}".rstrip("0").rstrip(".")


def _wall_summary(samples):
    if not samples:
        return None, "N/A (n=0)"
    middle = median(samples)
    spread = "smoke" if len(samples) == 1 else (
        f"range {_milliseconds(min(samples))}–{_milliseconds(max(samples))}"
    )
    return middle, f"{_milliseconds(middle)} (n={len(samples)}, {spread})"


def _perf_status(record):
    if record is None:
        return "not run"
    perf = record["perf"]
    if perf is None:
        return "unavailable (no perf record)"
    reason = perf.get("reason")
    if not reason and any(perf.get(event) is None for event, _ in PERF_EVENTS):
        reason = "no reason recorded for missing counters"
    if reason:
        reason = escape(" ".join(reason.splitlines()), quote=False)
        reason = reason.replace("\\", "\\\\").replace("|", r"\|")
        return f"{perf['status']} ({reason})"
    return perf["status"]


def _section(key, pair):
    case, opt, sanitizer = key
    records = (pair.get("baseline"), pair.get("mair"))
    statuses = [record["mair_status"] if record else "not run" for record in records]
    disabled = opt == "O0" or statuses[1] == "disabled-at-O0"
    comparable = statuses == ["baseline", "active"] and not disabled
    lines = [f"## {case} / {opt} / {sanitizer}", ""]
    if disabled:
        lines.extend(["MAIR is disabled at O0.", ""])
    lines.extend([
        _row("Metric", "Baseline", "MAIR", "Change"),
        _row("---", "---:", "---:", "---:"),
        _row("MAIR status", *statuses, "N/A"),
    ])
    for field, label in SIZES_AND_REFS:
        values = [record[field] if record else None for record in records]
        lines.append(_count_row(label, values, comparable))

    samples = [record["wall_ns"] if record else [] for record in records]
    medians, cells = zip(*(_wall_summary(side) for side in samples))
    timing_change = _change(*medians, comparable and all(len(side) >= 2 for side in samples))
    lines.append(_row("Wall median (ms)", *cells, timing_change))

    lines.append(_row("Perf status", *(_perf_status(record) for record in records), "N/A"))
    for event, label in PERF_EVENTS:
        counts = [record["perf"].get(event) if record and record["perf"] else None
                  for record in records]
        lines.append(_count_row(f"{label} (count)", counts, comparable))
    return lines


def render(records: list[dict]) -> str:
    """Pair baseline and MAIR records for each case, optimization level and sanitizer."""
    pairs = {}
    for record in records:
        key = (record["case"], record["opt"], record["sanitizer"])
        variant = record["variant"].lower()
        if variant not in ("baseline", "mair"):
            raise ValueError(f"unknown variant {variant!r} for {key}")
        pair = pairs.setdefault(key, {})
        if variant in pair:
            raise ValueError(f"duplicate {variant} record for {key}")
        pair[variant] = record

    lines = ["# E2E measurements", ""]
    if not pairs:
        lines.append("No records.")
    else:
        lines.extend([
            "Change = (MAIR − baseline) / baseline. A missing variant or zero baseline gives N/A.",
            "Wall time shows the median in milliseconds, sample count (n), and observed min–max range. "
            "A single sample is a smoke timing.",
        ])
        for key in sorted(pairs):
            lines.append("")
            lines.extend(_section(key, pairs[key]))
    return "\n".join(lines) + "\n"
