#!/usr/bin/env python3
"""Почасовой/суточный отчёт по JSONL-манифесту и метрикам симуляции.

Рендерер не запускает симуляцию. Накопительные метрики раскладываются на
непересекающиеся окна фиксированной длины через разности сумм и сумм квадратов.
Моментальные состояния, спрос и заторы усредняются только по фактическим
образцам time_series; отсутствующие наблюдения не заменяются нулём.
"""

from __future__ import annotations

import argparse
import csv
import html
import json
import math
import statistics
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Iterable


DEFAULT_WINDOW_SEC = 900.0
EPSILON = 1.0e-6

# Поля с накопительными суммами: (идентификатор результата, сумма, сумма квадратов,
# счётчик, подпись, единица). Квадраты нужны для межпоездочного SD, а не для
# доверительного интервала среднего.
DISTRIBUTIONS = {
    "tti": {
        "sum": "tti_sum", "sq_sum": "tti_sq_sum", "count": "tti_sample_count",
        "label": "TTI к исходному маршруту", "unit": "отношение",
    },
    "ttt": {
        "sum": "completed_travel_time_sec", "sq_sum": "completed_travel_time_sq_sec2",
        "count": "completed_trip_count", "label": "Время завершённых поездок (TTT)", "unit": "с",
    },
}

STATE_FIELDS = {
    "physical_free_flow_agents": ("Физический свободный поток", "агентов"),
    "physical_queue_agents": ("Физическая очередь", "агентов"),
    "virtual_buffer_agents": ("Виртуальный буфер", "агентов"),
    "waiting_admission_agents": ("Ожидание допуска", "агентов"),
    "pending_route_agents": ("Ожидание маршрута", "агентов"),
}
DEMAND_FIELDS = {
    "demand_time_sec": ("Время всего спроса", "агент·с"),
    "total_travel_time_sec": ("Время начатых поездок", "агент·с"),
    "external_wait_time_sec": ("Внешнее ожидание", "агент·с"),
    "requested_trips": ("Запрошенные поездки", "поездок"),
    "completed_trips": ("Завершённые поездки", "поездок"),
    "unfinished_trips": ("Незавершённые поездки", "поездок"),
    "unresolved_demand": ("Неразрешённый спрос", "поездок"),
}

CUMULATIVE_FIELDS = {
    "completed_travel_time_sec": ("Накопительное время завершённых поездок", "агент·с"),
    "completed_trip_count": ("Накопительное число завершённых поездок", "поездок"),
    "cumulative_mean_ttt_sec": ("Накопительное среднее TTT", "с"),
}
CONGESTION_FIELDS = {
    "max_edge_load": ("Максимум загрузки ребра", "доля visual_capacity"),
    "over_jam_edges": ("Рёбра выше jam_capacity", "рёбер"),
    "teleported_jam_count": ("Переносы при заторе", "событий"),
    "edge_queue_error_l1": ("Ошибка очередей L1", "агентов"),
    "edge_occupancy_error_l1": ("Ошибка занятости L1", "агентов"),
}

def finite_number(value: Any) -> bool:
    return type(value) in (int, float) and math.isfinite(float(value))


def same_time(left: Any, right: float) -> bool:
    return finite_number(left) and math.isclose(float(left), right, rel_tol=0.0, abs_tol=EPSILON)


def as_float(value: Any) -> float | None:
    return float(value) if finite_number(value) else None


def read_json(path: Path) -> dict[str, Any]:
    def reject(value: str) -> None:
        raise ValueError(f"{path}: недопустимое число {value}")

    def parse_float(value: str) -> float:
        parsed = float(value)
        if not math.isfinite(parsed):
            reject(value)
        return parsed

    raw = json.loads(path.read_text(encoding="utf-8"), parse_constant=reject, parse_float=parse_float)
    if not isinstance(raw, dict) or not raw:
        raise ValueError(f"{path}: ожидается непустой объект JSON")
    return raw


def load_manifest(path: Path) -> list[dict[str, Any]]:
    records: list[dict[str, Any]] = []
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        if not line.strip():
            continue
        try:
            record = json.loads(line)
        except json.JSONDecodeError as error:
            raise ValueError(f"{path}:{line_number}: некорректный JSONL: {error}") from error
        if not isinstance(record, dict):
            raise ValueError(f"{path}:{line_number}: запись должна быть объектом")
        if record.get("status") != "completed" or record.get("exit_code") != 0:
            continue
        metrics_path = Path(record.get("metrics_path", ""))
        if not metrics_path.is_file():
            raise ValueError(f"{path}:{line_number}: отсутствует metrics_path {metrics_path}")
        policy = str(record.get("policy", ""))
        if policy.startswith("oracle_"):
            policy = policy.removeprefix("oracle_")
        if policy not in ("td_alt", "so", "ue"):
            raise ValueError(f"{path}:{line_number}: ожидается policy td_alt/oracle_so/oracle_ue, получено {policy!r}")
        raw = read_json(metrics_path)
        raw_policy = raw.get("policy")
        if raw_policy not in (record.get("policy"), policy, f"oracle_{policy}"):
            raise ValueError(f"{path}:{line_number}: policy в metrics JSON противоречит manifest")
        demand_mode = raw.get("demand_mode", record.get("demand_mode", "closed_loop"))
        if demand_mode not in ("closed_loop", "record", "fixed_replay"):
            raise ValueError(f"{path}:{line_number}: неподдерживаемый demand_mode {demand_mode!r}")
        if record.get("demand_mode", demand_mode) != demand_mode:
            raise ValueError(f"{path}:{line_number}: demand_mode в manifest и metrics расходятся")
        records.append({"manifest": record, "metrics_path": metrics_path.resolve(), "raw": raw,
                        "policy": policy, "demand_mode": demand_mode})
    if not records:
        raise ValueError(f"{path}: нет завершённых td_alt/SO/UE запусков")
    return records


def _series(raw: dict[str, Any]) -> list[dict[str, Any]]:
    samples = raw.get("time_series")
    if not isinstance(samples, list) or not samples:
        raise ValueError("metrics JSON: отсутствует непустой time_series")
    result: list[dict[str, Any]] = []
    previous = -math.inf
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict) or not finite_number(sample.get("sim_time_sec")):
            raise ValueError(f"time_series[{index}]: отсутствует конечный sim_time_sec")
        stamp = float(sample["sim_time_sec"])
        if stamp < 0 or stamp <= previous:
            raise ValueError(f"time_series[{index}]: sim_time_sec должен строго возрастать")
        result.append(sample)
        previous = stamp
    return result


def _value_at(samples: list[dict[str, Any]], field: str, target: float) -> float | None:
    if not samples:
        return None
    for sample in samples:
        if same_time(sample.get("sim_time_sec"), target):
            return as_float(sample.get(field))
    return None


def _sample_indices(samples: list[dict[str, Any]], start: float, end: float) -> list[int]:
    # Окна строго полуоткрытые: граничная выборка принадлежит следующему окну.
    return [index for index, sample in enumerate(samples)
            if start - EPSILON <= float(sample["sim_time_sec"]) < end - EPSILON]


def _expected_samples(start: float, end: float, declared_interval: float | None) -> int | None:
    if not declared_interval or declared_interval <= 0:
        return None
    first_index = math.ceil(start / declared_interval - EPSILON)
    end_index = math.ceil(end / declared_interval - EPSILON)
    return max(0, end_index - first_index)


def _mean_samples(samples: list[dict[str, Any]], indices: Iterable[int], field: str,
                  nominal_duration: float, declared_interval: float | None,
                  include_end: bool) -> dict[str, Any]:
    values = [as_float(samples[index].get(field)) for index in indices]
    values = [value for value in values if value is not None]
    expected = _expected_samples(0.0, nominal_duration, declared_interval)
    coverage = (len(values) / expected if expected else None)
    return {"mean": statistics.fmean(values) if values else None, "sample_count": len(values),
            "expected_sample_count": expected, "coverage": coverage}


def _distribution_window(samples: list[dict[str, Any]], start: float, end: float,
                          kind: str) -> dict[str, Any]:
    spec = DISTRIBUTIONS[kind]
    begin = _value_at(samples, spec["sum"], start)
    finish = _value_at(samples, spec["sum"], end)
    begin_sq = _value_at(samples, spec["sq_sum"], start)
    finish_sq = _value_at(samples, spec["sq_sum"], end)
    begin_count = _value_at(samples, spec["count"], start)
    finish_count = _value_at(samples, spec["count"], end)
    result: dict[str, Any] = {"mean": None, "sample_sd": None, "count": None, "sum_delta": None,
                              "sq_sum_delta": None, "status": "missing_boundary"}
    values = (begin, finish, begin_sq, finish_sq, begin_count, finish_count)
    if not all(value is not None for value in values):
        return result
    delta_sum = finish - begin
    delta_sq = finish_sq - begin_sq
    delta_count = finish_count - begin_count
    result.update(sum_delta=delta_sum, sq_sum_delta=delta_sq, count=delta_count, status="complete")
    if delta_count < -EPSILON or delta_sq < -EPSILON or delta_sum < -EPSILON:
        result["status"] = "invalid_nonmonotonic_cumulative"
        result.update(mean=None, sample_sd=None)
        return result
    count = int(round(delta_count))
    if count < 0 or abs(delta_count - count) > 1e-5:
        result["status"] = "invalid_non_integer_count"
        return result
    if count:
        result["mean"] = delta_sum / count
    if count >= 2:
        variance = (delta_sq - (delta_sum * delta_sum) / count) / (count - 1)
        # Floating cancellation can produce a tiny negative value for a valid
        # constant sample; a material negative value is retained as invalid.
        tolerance = 1.0e-9 * max(1.0, abs(delta_sq), abs(delta_sum * delta_sum / count))
        if variance < -tolerance:
            result["status"] = "invalid_negative_variance"
        else:
            result["sample_sd"] = math.sqrt(max(0.0, variance))
    return result


def _window_rows(run: dict[str, Any], window_sec: float) -> list[dict[str, Any]]:
    raw = run["raw"]
    samples = _series(raw)
    duration = as_float(raw.get("duration_sec"))
    actual = as_float(raw.get("actual_sim_time_sec"))
    if duration is None or duration <= 0:
        duration = actual if actual and actual > 0 else float(samples[-1]["sim_time_sec"])
    if actual is None:
        actual = float(samples[-1]["sim_time_sec"])
    if actual < 0:
        raise ValueError(f"{run['metrics_path']}: отрицательный actual_sim_time_sec")
    declared = as_float(raw.get("time_series_sample_interval_sec"))
    last_observed = float(samples[-1]["sim_time_sec"])
    rows: list[dict[str, Any]] = []
    ordinal = 0
    start = 0.0
    while start < duration - EPSILON:
        nominal_end = min(start + window_sec, duration)
        observed_end = min(nominal_end, last_observed, actual)
        final_nominal = nominal_end >= duration - EPSILON
        indices = _sample_indices(samples, start, observed_end)
        endpoint = next((float(sample["sim_time_sec"]) for sample in samples
                         if same_time(sample.get("sim_time_sec"), nominal_end)), None)
        start_point = next((float(sample["sim_time_sec"]) for sample in samples
                            if same_time(sample.get("sim_time_sec"), start)), None)
        observed_start = start_point if start_point is not None else (float(samples[indices[0]]["sim_time_sec"]) if indices else None)
        last_at_or_before = [float(sample["sim_time_sec"]) for sample in samples
                             if start - EPSILON <= float(sample["sim_time_sec"]) <= observed_end + EPSILON]
        observed_last = endpoint if endpoint is not None and endpoint <= observed_end + EPSILON else (max(last_at_or_before) if last_at_or_before else None)
        full_boundary = (same_time(start_point, start) and same_time(endpoint, nominal_end)
                         and same_time(observed_end, nominal_end))
        status = "complete" if full_boundary else "partial" if observed_last is not None and observed_last > start + EPSILON else "missing_samples"
        row: dict[str, Any] = {
            "ordinal": ordinal, "start_sec": start, "end_sec": nominal_end,
            "nominal_duration_sec": nominal_end - start,
            "observed_start_sec": observed_start, "observed_end_sec": observed_last,
            "observed_duration_sec": (observed_last - observed_start) if observed_start is not None and observed_last is not None else 0.0,
            "coverage": (max(0.0, min(nominal_end, actual, last_observed) - start) / (nominal_end - start)
                         if nominal_end > start else 0.0),
            "status": status, "time_series_sample_count": 0,
            "time_series_expected_sample_count": None,
            "time_series_sample_coverage": None,
            "distributions": {}, "state": {}, "demand": {}, "congestion": {}, "cumulative": {},
        }
        end_sample = next((sample for sample in samples if same_time(sample.get("sim_time_sec"), nominal_end)), None)
        if end_sample is None and status == "partial" and observed_last is not None:
            end_sample = next((sample for sample in samples if same_time(sample.get("sim_time_sec"), observed_last)), None)
        if end_sample is not None:
            cumulative_sum = as_float(end_sample.get("completed_travel_time_sec"))
            cumulative_sq = as_float(end_sample.get("completed_travel_time_sq_sec2"))
            cumulative_count = as_float(end_sample.get("completed_trip_count"))
            cumulative_mean = cumulative_sum / cumulative_count if cumulative_sum is not None and cumulative_count and cumulative_count > 0 else None
            cumulative_sd = None
            if cumulative_sum is not None and cumulative_sq is not None and cumulative_count is not None and cumulative_count >= 2:
                variance = (cumulative_sq - cumulative_sum * cumulative_sum / cumulative_count) / (cumulative_count - 1)
                tolerance = 1.0e-9 * max(1.0, abs(cumulative_sq), abs(cumulative_sum * cumulative_sum / cumulative_count))
                if variance >= -tolerance:
                    cumulative_sd = math.sqrt(max(0.0, variance))
            row["cumulative"] = {
                "completed_travel_time_sec": cumulative_sum,
                "completed_trip_count": cumulative_count,
                "cumulative_mean_ttt_sec": cumulative_mean,
                "cumulative_ttt_sample_sd_sec": cumulative_sd,
                "sample_time_sec": as_float(end_sample.get("sim_time_sec")),
            }
        for kind in DISTRIBUTIONS:
            # A partial window ends at the last actually observed sample; no interpolation is made.
            delta_end = observed_last if status == "partial" else nominal_end
            delta_start = start_point if status == "partial" and start_point is not None else start
            row["distributions"][kind] = _distribution_window(samples, delta_start, delta_end, kind) if delta_end is not None and delta_end > delta_start else {"status": "missing_boundary", "mean": None, "sample_sd": None, "count": None, "sum_delta": None, "sq_sum_delta": None}
            if status == "missing_samples":
                row["distributions"][kind]["status"] = "missing_boundary"
        if status == "missing_samples" or start_point is None or endpoint is None:
            for kind in DISTRIBUTIONS:
                row["distributions"][kind].update(status="missing_boundary", mean=None, sample_sd=None)
        row["time_series_sample_count"] = len(indices)
        expected = _expected_samples(start, nominal_end, declared)
        row["time_series_expected_sample_count"] = expected
        row["time_series_sample_coverage"] = len(indices) / expected if expected else None
        for target, fields in ((row["state"], STATE_FIELDS), (row["demand"], DEMAND_FIELDS), (row["congestion"], CONGESTION_FIELDS)):
            for field, (label, _unit) in fields.items():
                target[field] = _mean_samples(samples, indices, field, nominal_end - start, declared, final_nominal)
        rows.append(row)
        ordinal += 1
        start = nominal_end
    return rows


def _overall_summary(raw: dict[str, Any]) -> dict[str, Any]:
    metrics = raw.get("metrics", {})
    if not isinstance(metrics, dict):
        metrics = {}
    requested = as_float(metrics.get("demand_requested"))
    completed = as_float(metrics.get("completed_trip_count"))
    ttt_sum = as_float(metrics.get("completed_travel_time_sec"))
    ttt_sq_sum = as_float(metrics.get("completed_travel_time_sq_sec2"))
    tti_count = as_float(metrics.get("tti_sample_count"))
    tti_sum = as_float(metrics.get("tti_sum"))
    tti_sq_sum = as_float(metrics.get("tti_sq_sum"))

    def sample_sd(total: float | None, square_total: float | None, count: float | None) -> float | None:
        if total is None or square_total is None or count is None or count < 2 or count != round(count):
            return None
        variance = (square_total - total * total / count) / (count - 1)
        tolerance = 1.0e-9 * max(1.0, abs(square_total), abs(total * total / count))
        return math.sqrt(max(0.0, variance)) if variance >= -tolerance else None

    return {
        "requested_trips": requested,
        "completed_trips": completed,
        "completion_rate_pct": 100.0 * completed / requested if requested and completed is not None else None,
        "unresolved_trips": as_float(metrics.get("demand_unresolved")),
        "demand_tape_counts": ({key: as_float(tape.get(key)) for key in
            ("due_events", "dispatched_events", "pending_backlog_events", "rejected_events")}
            if isinstance((tape := raw.get("demand_tape")), dict) else None),
        "completed_travel_time_sec": ttt_sum,
        "mean_ttt_sec": ttt_sum / completed if ttt_sum is not None and completed and completed > 0 else None,
        "ttt_sample_sd_sec": sample_sd(ttt_sum, ttt_sq_sum, completed),
        "ttt_sample_count": int(completed) if completed is not None and completed >= 0 else None,
        "mean_tti": tti_sum / tti_count if tti_sum is not None and tti_count and tti_count > 0 else None,
        "tti_sample_sd": sample_sd(tti_sum, tti_sq_sum, tti_count),
        "tti_sample_count": int(tti_count) if tti_count is not None and tti_count >= 0 else None,
    }


def _source_info(path: Path) -> dict[str, Any]:
    import hashlib
    return {"path": str(path.resolve()), "uri": path.resolve().as_uri(),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def build_summary(manifest_path: Path, window_sec: float = DEFAULT_WINDOW_SEC) -> dict[str, Any]:
    if not finite_number(window_sec) or window_sec <= 0:
        raise ValueError("window_sec должен быть конечным положительным числом")
    records = load_manifest(manifest_path)
    runs = []
    for record in records:
        raw = record["raw"]
        runs.append({
            "run_id": record["manifest"].get("run_id"), "run_name": record["manifest"].get("run_name"),
            "policy": record["policy"], "demand_mode": record["demand_mode"],
            "demand_tape_hash": raw.get("demand_tape_hash"), "demand_tape": raw.get("demand_tape"),
            "groups": record["manifest"].get("groups", []),
            "metrics_path": str(record["metrics_path"]),
            "manifest": record["manifest"], "source": _source_info(record["metrics_path"]),
            "windows": _window_rows(record, float(window_sec)),
            "overall": _overall_summary(raw),
            "demand_tape_hash": raw.get("demand_tape_hash"),
            "demand_tape": raw.get("demand_tape"),
            "duration_sec": raw.get("duration_sec"), "actual_sim_time_sec": raw.get("actual_sim_time_sec"),
        })
    return {
        "schema_version": 1, "kind": "daily_windowed_renderer", "generated_at": datetime.now(timezone.utc).isoformat(),
        "window_sec": float(window_sec), "manifest": _source_info(manifest_path),
        "interpretation": "Окна неперекрывающиеся: [k·window, (k+1)·window); samples состояний включают начало и исключают конец. Оконные TTT/TTI — средние среди валидных поездок, завершённых/учтённых именно в окне; TTT не описывает всех стартовавших поездок и может быть смещён цензурированием незавершённых поездок. SD — выборочное межпоездочное стандартное отклонение, не доверительный интервал. SO/UE использовали один initial_demand_hash, но фактически выпущенная последовательность поездок различается из-за обратной связи профильного выпуска; это не парное сравнение при фиксированном полном спросе. Различия совместимы с эффектом системы политика+профиль, причинность по одной паре не установлена.",
        "runs": runs,
    }


def _display(value: Any) -> str:
    if value is None:
        return "N/A"
    if isinstance(value, float):
        return f"{value:.6g}"
    return str(value)


def _field_label(fields: dict[str, Any], field: str) -> str:
    value = fields[field]
    if isinstance(value, dict):
        return str(value.get("label", field))
    return str(value[0])


def _series_id(run: dict[str, Any]) -> str:
    return f"{run['policy']}.{run['demand_mode']}.{run.get('run_name') or run.get('run_id') or 'run'}"


def _panel_svg(summary: dict[str, Any], category: str, title: str,
               fields: dict[str, Any], distribution: bool = False,
               cumulative: bool = False) -> str:
    runs = summary["runs"]
    width, height = 1000, 470
    left, right, top, bottom = 70, 950, 45, 380
    points: list[tuple[float, float, str, str]] = []
    bands: list[tuple[float, float, float, str, str]] = []
    for run in runs:
        for row in run["windows"]:
            for field in fields:
                if cumulative:
                    payload = row.get("cumulative", {})
                    value = payload.get(field)
                    sd = payload.get("cumulative_ttt_sample_sd_sec") if field == "cumulative_mean_ttt_sec" else None
                else:
                    payload = row["distributions"][field] if distribution else row[category].get(field)
                    value = payload.get("mean") if isinstance(payload, dict) else None
                    sd = payload.get("sample_sd") if isinstance(payload, dict) else None
                if finite_number(value):
                    points.append((float(row["ordinal"]), float(value), _series_id(run), field))
                    if finite_number(sd):
                        bands.append((float(row["ordinal"]), float(value) - float(sd), float(value) + float(sd), _series_id(run), field))
    values = [point[1] for point in points]
    values.extend(value for _, low_band, high_band, _, _ in bands for value in (low_band, high_band))
    if values:
        low, high = min(values), max(values)
        pad = (high - low) * 0.12 or max(abs(high) * 0.05, 1.0)
        low -= pad; high += pad
    else:
        low, high = 0.0, 1.0
    max_window = max((len(run["windows"]) for run in runs), default=1)
    def px(value: float) -> float:
        return left + (value / max(1, max_window - 1)) * (right - left)
    def py(value: float) -> float:
        return bottom - (value - low) / (high - low) * (bottom - top)
    colors = ["#1767a4", "#d26018", "#2a8c5a", "#8657b5", "#a44b2a"]
    lines: list[str] = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" role="img" aria-label="{html.escape(title)}">',
        '<rect width="100%" height="100%" fill="white"/><g font-family="system-ui,sans-serif" fill="#17253a">',
        f'<text x="{left}" y="25" font-size="18" font-weight="700">{html.escape(title)}</text>']
    for tick in range(5):
        value = low + (high - low) * tick / 4
        y = py(value)
        lines.append(f'<path d="M {left} {y:.2f} H {right}" stroke="#d6dfea"/><text x="{left-8}" y="{y+4:.2f}" text-anchor="end" font-size="12">{_display(value)}</text>')
    for index in range(max_window):
        x = px(float(index))
        lines.append(f'<path d="M {x:.2f} {top} V {bottom}" stroke="#edf0f4"/><text x="{x:.2f}" y="{bottom+23}" text-anchor="middle" font-size="11">{index}</text>')
    for run_index, run in enumerate(runs):
        for field_index, field in enumerate(fields):
            valid = []
            band_values = []
            for row in run["windows"]:
                if cumulative:
                    payload = row.get("cumulative", {})
                    value = payload.get(field)
                    sd = payload.get("cumulative_ttt_sample_sd_sec") if field == "cumulative_mean_ttt_sec" else None
                else:
                    payload = row["distributions"][field] if distribution else row[category].get(field)
                    value = payload.get("mean") if isinstance(payload, dict) else None
                    sd = payload.get("sample_sd") if isinstance(payload, dict) else None
                if finite_number(value):
                    valid.append((float(row["ordinal"]), float(value)))
                    if finite_number(sd):
                        band_values.append((float(row["ordinal"]), float(value) - float(sd), float(value) + float(sd)))
            if not valid:
                continue
            color = colors[(run_index * len(fields) + field_index) % len(colors)]
            if band_values:
                polygon = " ".join(f'{px(x):.2f},{py(y_high):.2f}' for x, _y_low, y_high in band_values)
                polygon += " " + " ".join(f'{px(x):.2f},{py(y_low):.2f}' for x, y_low, _y_high in reversed(band_values))
                lines.append(f'<polygon points="{polygon}" fill="{color}" fill-opacity="0.16" data-band="{html.escape(_series_id(run) + "." + field)}"/>')
            path = " ".join(f'{"M" if index == 0 else "L"} {px(x):.2f} {py(y):.2f}' for index, (x, y) in enumerate(valid))
            label = f'{run["policy"].upper()} · {run["demand_mode"]} · {_field_label(fields, field)}'
            lines.append(f'<path d="{path}" fill="none" stroke="{color}" stroke-width="2" data-series="{html.escape(_series_id(run) + "." + field)}"/>')
            for x, y in valid:
                lines.append(f'<circle cx="{px(x):.2f}" cy="{py(y):.2f}" r="3" fill="{color}"><title>{html.escape(label)} · окно {int(x)}: {_display(y)}</title></circle>')
    legend_y = bottom + 47
    legend_index = 0
    for run_index, run in enumerate(runs):
        for field_index, field in enumerate(fields):
            color = colors[(run_index * len(fields) + field_index) % len(colors)]
            x = left + (legend_index % 2) * 450
            y = legend_y + (legend_index // 2) * 20
            lines.append(f'<path d="M {x} {y-4} h 24" stroke="{color}" stroke-width="2"/><text x="{x+30}" y="{y}">{html.escape(run["policy"].upper() + " · " + _field_label(fields, field))}</text>')
            legend_index += 1
    if not points:
        lines.append(f'<text x="{width/2}" y="{(top+bottom)/2}" text-anchor="middle">Нет пригодных наблюдений</text>')
    lines.append("</g></svg>")
    return "".join(lines)


def _cumulative_svg(summary: dict[str, Any]) -> str:
    specs = (
        ("completed_travel_time_sec", "Накопительное время завершённых поездок", "агент·с"),
        ("completed_trip_count", "Накопительное число завершённых поездок", "поездок"),
        ("cumulative_mean_ttt_sec", "Накопительное среднее TTT", "с"),
    )
    width, height = 1000, 790
    left, right, top, panel_height, gap, bottom = 100, 950, 42, 205, 35, 30
    max_window = max((len(run["windows"]) for run in summary["runs"]), default=1)
    colors = ["#1767a4", "#d26018", "#2a8c5a", "#8657b5"]
    def px(value: float) -> float:
        return left + (value / max(1, max_window - 1)) * (right - left)
    lines = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" role="img" aria-label="Накопительные итоги с раздельными шкалами">',
             '<rect width="100%" height="100%" fill="white"/><g font-family="system-ui,sans-serif" fill="#17253a">',
             '<text x="100" y="24" font-size="19" font-weight="700">Накопительные итоги: отдельная шкала для каждой величины</text>']
    for panel_index, (field, title, unit) in enumerate(specs):
        panel_top = top + panel_index * (panel_height + gap)
        panel_bottom = panel_top + panel_height
        points = []
        bands = []
        for run_index, run in enumerate(summary["runs"]):
            for row in run["windows"]:
                value = row.get("cumulative", {}).get(field)
                if finite_number(value):
                    points.append((float(row["ordinal"]), float(value), run["policy"], run_index))
                    if field == "cumulative_mean_ttt_sec" and finite_number(row.get("cumulative", {}).get("cumulative_ttt_sample_sd_sec")):
                        sd = float(row["cumulative"]["cumulative_ttt_sample_sd_sec"])
                        bands.append((float(row["ordinal"]), float(value) - sd, float(value) + sd, _series_id(run), run_index))
        values = [p[1] for p in points] + [v for _, low, high, _, _ in bands for v in (low, high)]
        if values:
            low, high = min(values), max(values)
            pad = (high - low) * 0.12 or max(abs(high) * 0.05, 1.0)
            low -= pad; high += pad
        else:
            low, high = 0.0, 1.0
        def py(value: float) -> float:
            return panel_bottom - (value - low) / (high - low) * panel_height
        lines.append(f'<g data-panel="{html.escape(field)}" aria-label="{html.escape(title)} в {html.escape(unit)}">')
        lines.append(f'<text x="{left}" y="{panel_top-12}" font-size="16" font-weight="700">{html.escape(title)} [{html.escape(unit)}]</text>')
        for tick in range(5):
            value = low + (high - low) * tick / 4
            y = py(value)
            lines.append(f'<path d="M {left} {y:.2f} H {right}" stroke="#d6dfea"/><text x="{left-8}" y="{y+4:.2f}" text-anchor="end" font-size="12">{_display(value)}</text>')
        for index in range(max_window):
            x = px(float(index))
            lines.append(f'<path d="M {x:.2f} {panel_top} V {panel_bottom}" stroke="#edf0f4"/>')
        for run_index, run in enumerate(summary["runs"]):
            valid = []
            band_values = []
            for row in run["windows"]:
                value = row.get("cumulative", {}).get(field)
                if finite_number(value):
                    valid.append((float(row["ordinal"]), float(value)))
                    if field == "cumulative_mean_ttt_sec" and finite_number(row.get("cumulative", {}).get("cumulative_ttt_sample_sd_sec")):
                        sd = float(row["cumulative"]["cumulative_ttt_sample_sd_sec"])
                        band_values.append((float(row["ordinal"]), float(value) - sd, float(value) + sd))
            if not valid:
                continue
            color = colors[run_index % len(colors)]
            if band_values:
                polygon = " ".join(f'{px(x):.2f},{py(y_high):.2f}' for x, _low, y_high in band_values)
                polygon += " " + " ".join(f'{px(x):.2f},{py(y_low):.2f}' for x, y_low, _high in reversed(band_values))
                lines.append(f'<polygon points="{polygon}" fill="{color}" fill-opacity="0.16" data-band="{html.escape(_series_id(run) + "." + field)}"/>')
            path = " ".join(f'{"M" if index == 0 else "L"} {px(x):.2f} {py(y):.2f}' for index, (x, y) in enumerate(valid))
            lines.append(f'<path d="{path}" fill="none" stroke="{color}" stroke-width="2" data-series="{html.escape(_series_id(run) + "." + field)}"/>')
            for x, y in valid:
                lines.append(f'<circle cx="{px(x):.2f}" cy="{py(y):.2f}" r="2.5" fill="{color}"><title>{html.escape(run["policy"].upper() + " · " + title)} · окно {int(x)}: {_display(y)}</title></circle>')
        lines.append('</g>')
        if panel_index == len(specs) - 1:
            for index in range(max_window):
                x = px(float(index))
                lines.append(f'<text x="{x:.2f}" y="{panel_bottom+20}" text-anchor="middle" font-size="11">{index}</text>')
    lines.append('</g></svg>')
    return "".join(lines)


def render_dashboard(summary: dict[str, Any]) -> str:
    panels = (("tti", "Оконное среднее TTI (полоса: ± выборочное SD)", {"tti": DISTRIBUTIONS["tti"]}, True),
              ("ttt", "Оконное среднее TTT завершившихся поездок (полоса: ± выборочное SD)", {"ttt": DISTRIBUTIONS["ttt"]}, True),
              ("cumulative", "Накопительные итоги: TTT, число завершений и среднее", CUMULATIVE_FIELDS, False),
              ("state", "Состояния сети: средние фактических samples", STATE_FIELDS, False),
              ("demand", "Спрос: средние фактических samples", DEMAND_FIELDS, False),
              ("congestion", "Заторы: средние фактических samples", CONGESTION_FIELDS, False))
    parts = ['<!doctype html><html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Суточные окна</title><style>body{font:14px/1.5 system-ui,sans-serif;max-width:1200px;margin:auto;padding:24px;background:#f3f6fb;color:#17253a}section{background:#fff;border:1px solid #d6dfea;border-radius:10px;padding:16px;margin:16px 0}svg{width:100%;height:auto}.warn{border-left:5px solid #c16a12;background:#fff7e9;padding:12px}table{border-collapse:collapse;width:100%;font-size:12px}th,td{padding:6px;border-bottom:1px solid #e0e7ef;text-align:right}th:first-child{text-align:left}.muted{color:#617087}code{overflow-wrap:anywhere}</style></head><body><h1>Суточный отчёт по окнам</h1>',
        f'<p>Окно: {_display(summary["window_sec"])} с; создано {html.escape(summary["generated_at"])}</p>',
        f'<div class="warn">{html.escape(summary["interpretation"])} Неполное последнее окно сохраняется со статусом partial и coverage.</div>']
    for run in summary["runs"]:
        overall = run.get("overall", {})
        parts.append(f'<section><h2>{html.escape(run["policy"].upper())} · {html.escape(run["demand_mode"])} · {html.escape(str(run.get("run_name") or run.get("run_id") or "run"))}</h2><p class="muted">groups: {html.escape(", ".join(run.get("groups", [])))} · metrics: <a href="{html.escape(run["source"]["uri"], quote=True)}">{html.escape(run["metrics_path"])}</a></p>')
        parts.append('<table><tr><th>Итог за запуск</th><th>Значение</th><th>Единица</th></tr>')
        for key, label, unit in (
            ("requested_trips", "Запрошено", "поездок"),
            ("completed_trips", "Завершено", "поездок"),
            ("completion_rate_pct", "Доля завершения", "%"),
            ("unresolved_trips", "Неразрешённый спрос", "поездок"),
            ("mean_ttt_sec", "Среднее TTT завершённых поездок", "с"),
            ("ttt_sample_sd_sec", "Выборочное SD TTT", "с"),
            ("mean_tti", "Среднее TTI", "отношение"),
            ("tti_sample_sd", "Выборочное SD TTI", "отношение"),
        ):
            parts.append(f'<tr><th>{label}</th><td>{_display(overall.get(key))}</td><td>{unit}</td></tr>')
        parts.append('</table><table><tr><th>Окно</th><th>Статус</th><th>Границы, с</th><th>Число samples</th><th>Coverage samples и полей (среднее)</th></tr>')

        for row in run["windows"]:
            parts.append(f'<tr><th>{row["ordinal"]}</th><td>{row["status"]}</td><td>{_display(row["start_sec"])}…{_display(row["end_sec"])}</td><td>{row["time_series_sample_count"]}/{_display(row["time_series_expected_sample_count"])}</td><td>{_display(row["time_series_sample_coverage"])}')
            for category in ("state", "demand", "congestion"):
                for field, payload in row[category].items():
                    parts.append(f'<br>{html.escape(_field_label({field: (field, "")}, field))}: {_display(payload["mean"])} (n={payload["sample_count"]}, coverage={_display(payload["coverage"])})')
            parts.append('</td></tr>')
        parts.append('</table></section>')
    for identifier, title, fields, distribution in panels:
        svg_name = f"daily_{identifier}.svg"
        svg = _cumulative_svg(summary) if identifier == "cumulative" else _panel_svg(summary, "distributions" if distribution else identifier, title, fields, distribution)
        parts.append(f'<section id="{identifier}"><h2>{html.escape(title)}</h2>{svg}<p><a href="{svg_name}">Сохранённый SVG</a></p></section>')
    parts.append('<section><h2>Оговорки об интерпретации</h2><p>TD-ALT record показывается отдельной базовой траекторией и не смешивается с replay или closed_loop. UE/SO fixed_replay можно интерпретировать как пару только при одинаковом demand_tape_hash и прошедших проверках состава событий/остатка. UE/SO closed_loop показывают outcome профильного замкнутого контура: последовательности выпуска и число заявок могут различаться, это не fixed-demand сравнение. Нельзя ранжировать total time между record/replay/closed_loop как причинный эффект.</p><p>Оконные TTT и TTI — средние по поездкам, завершившимся или получившим валидное наблюдение в данном неперекрывающемся окне. SD — выборочное межпоездочное стандартное отклонение, не доверительный интервал.</p></section>')
    parts.append('<section><h2>Формат чисел</h2><p>Для TTI/TTT среднее считается по Δsum/Δcount, а sample SD — по Δsumsq, Δsum и Δcount внутри окна. Для состояний, спроса и заторов приведены только средние по фактически присутствующим samples, их число и coverage; отсутствующие поля остаются N/A.</p></section></body></html>')
    return "".join(parts)


def _flatten_window(row: dict[str, Any], run: dict[str, Any]) -> dict[str, Any]:
    result: dict[str, Any] = {"run_id": run.get("run_id"), "policy": run["policy"],
        "demand_mode": run["demand_mode"], "groups": run.get("groups", []), "window": row["ordinal"],
        "start_sec": row["start_sec"], "end_sec": row["end_sec"], "status": row["status"],
        "nominal_duration_sec": row["nominal_duration_sec"], "observed_duration_sec": row["observed_duration_sec"],
        "coverage": row["coverage"], "time_series_sample_count": row["time_series_sample_count"],
        "time_series_expected_sample_count": row["time_series_expected_sample_count"],
        "time_series_sample_coverage": row["time_series_sample_coverage"]}
    for category, field_map in (("state", STATE_FIELDS), ("demand", DEMAND_FIELDS), ("congestion", CONGESTION_FIELDS)):
        for field, payload in row[category].items():
            prefix = f"{category}.{field}"
            result[f"{prefix}.label"] = field_map[field][0]
            result[f"{prefix}.unit"] = field_map[field][1]
            for key, value in payload.items():
                result[f"{prefix}.{key}"] = value
    for field, payload in row["distributions"].items():
        prefix = f"distributions.{field}"
        result[f"{prefix}.label"] = DISTRIBUTIONS[field]["label"]
        result[f"{prefix}.unit"] = DISTRIBUTIONS[field]["unit"]
        for key, value in payload.items():
            result[f"{prefix}.{key}"] = value
    for field, value in row.get("cumulative", {}).items():
        result[f"cumulative.{field}"] = value
    return result


def write_outputs(summary: dict[str, Any], output: Path) -> None:
    output.mkdir(parents=True, exist_ok=True)
    (output / "daily_summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    rows = [_flatten_window(row, run) for run in summary["runs"] for row in run["windows"]]
    fields = list(dict.fromkeys(key for row in rows for key in row))
    with (output / "daily_windows.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    for identifier, title, fields_map, distribution in (("tti", "Оконное среднее TTI (полоса: ± выборочное SD)", {"tti": DISTRIBUTIONS["tti"]}, True),
        ("ttt", "Оконное среднее TTT завершившихся поездок (полоса: ± выборочное SD)", {"ttt": DISTRIBUTIONS["ttt"]}, True),
        ("cumulative", "Накопительные итоги: TTT, число завершений и среднее", CUMULATIVE_FIELDS, False),
        ("state", "Состояния сети: средние фактических samples", STATE_FIELDS, False),
        ("demand", "Спрос: средние фактических samples", DEMAND_FIELDS, False),
        ("congestion", "Заторы: средние фактических samples", CONGESTION_FIELDS, False)):
        (output / f"daily_{identifier}.svg").write_text(_cumulative_svg(summary) if identifier == "cumulative" else _panel_svg(summary, "distributions" if distribution else identifier, title, fields_map, distribution), encoding="utf-8")
    (output / "daily_dashboard.html").write_text(render_dashboard(summary), encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True, help="JSONL-реестр серии")
    parser.add_argument("--output", type=Path, required=True, help="Каталог отчёта")
    parser.add_argument("--window-sec", type=float, default=DEFAULT_WINDOW_SEC, help="Длина окна, по умолчанию 900")
    args = parser.parse_args(argv)
    print("[1/2] Чтение manifest.jsonl и metrics.json, без запуска симуляции", flush=True)
    summary = build_summary(args.manifest.resolve(), args.window_sec)
    write_outputs(summary, args.output.resolve())
    print(f"[2/2] Готово: {args.output}; запусков={len(summary['runs'])}; окон={sum(len(run['windows']) for run in summary['runs'])}", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as error:
        print(f"Ошибка renderer: {error}", file=sys.stderr)
        raise SystemExit(2)
