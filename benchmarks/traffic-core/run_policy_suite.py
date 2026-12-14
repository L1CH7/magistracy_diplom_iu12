#!/usr/bin/env python3
"""Последовательная серия C++-прогонов: TOML-конфигурации, группы и JSONL-реестр."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import shlex
import subprocess
import sys
import threading
import time
import tomllib
import uuid
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


HEARTBEAT_SECONDS = 5.0
RUN_DEFAULTS = {
    "agents": 100000, "asf": 1, "accel": 1000.0, "duration": 600,
    "data": "/app/data", "affinity_sim": 1, "use_affinity": True,
    "chaos": 0, "wp_dist": [1.0], "policy": "oracle_so",
    "forecast_mode": "rolling_edge_occupancy", "seed": 12648430, "dt": 5.0,
}
RUN_EXTRA_KEYS = {
    "policy", "forecast_mode", "demand_mode", "demand_tape",
    "depends_on", "demand_tape_hash_from",
}
FORECAST_MODES = ("rolling_edge_occupancy",)
POLICIES = ("td_alt", "oracle_ue", "oracle_so")
DEMAND_MODES = ("closed_loop", "record", "fixed_replay")
LEGACY_POLICY = {"so": "oracle_so", "ue": "oracle_ue"}
TAPE_CAPABILITY_TOKENS = ("demand_mode", "record", "fixed_replay", "demand_tape")


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


def sha256(payload: bytes) -> str:
    return hashlib.sha256(payload).hexdigest()


def resolve_path(value: str | Path, base: Path) -> Path:
    path = Path(value)
    return (base / path).resolve() if not path.is_absolute() else path.resolve()


def nonempty_string(value: Any, label: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise ValueError(f"{label}: ожидается непустая строка")
    return value


def positive_integer(value: Any, label: str) -> int:
    if type(value) is not int or value <= 0:
        raise ValueError(f"{label}: ожидается положительное целое")
    return value


def check_keys(table: Any, allowed: set[str], label: str) -> None:
    if not isinstance(table, dict):
        raise ValueError(f"{label}: ожидается таблица TOML")
    unknown = table.keys() - allowed
    if unknown:
        raise ValueError(f"{label}: неизвестные ключи: {', '.join(sorted(unknown))}")


def validate_values(values: dict[str, Any]) -> None:
    # Не допускаем молчаливое преобразование bool в число и опечатки в ключах.
    for key, lower, upper in (
        ("agents", 1, 2**32 - 1), ("asf", 1, 65535),
        ("duration", 1, 2**32 - 1), ("affinity_sim", 0, 2**32 - 1),
        ("chaos", 0, 100), ("seed", 0, 2**32 - 1),
    ):
        value = values[key]
        if type(value) is not int or not lower <= value <= upper:
            raise ValueError(f"{key}: ожидается целое от {lower} до {upper}")
    for key in ("accel", "dt"):
        value = values[key]
        if type(value) not in (int, float) or not math.isfinite(value) or value <= 0:
            raise ValueError(f"{key}: ожидается конечное положительное число")
    if type(values["use_affinity"]) is not bool:
        raise ValueError("use_affinity: ожидается bool")
    policy = values.get("policy")
    if isinstance(policy, str):
        policy = LEGACY_POLICY.get(policy, policy)
    if policy not in POLICIES:
        raise ValueError("policy: допускаются td_alt, oracle_ue, oracle_so; legacy so/ue тоже принимаются")
    values["policy"] = policy
    if values.get("forecast_mode") is None:
        values["forecast_mode"] = "rolling_edge_occupancy"
    if values["forecast_mode"] != "rolling_edge_occupancy":
        raise ValueError("forecast_mode: ожидается rolling_edge_occupancy")
    demand_mode = values.get("demand_mode", "closed_loop")
    if demand_mode not in DEMAND_MODES:
        raise ValueError(f"demand_mode: допускаются {', '.join(DEMAND_MODES)}")
    tape = values.get("demand_tape")
    if demand_mode == "closed_loop":
        if tape is not None:
            raise ValueError("closed_loop: demand_tape запрещён")
    else:
        nonempty_string(tape, f"{demand_mode}.demand_tape")
    dependency = values.get("depends_on")
    hash_source = values.get("demand_tape_hash_from")
    if dependency is not None:
        nonempty_string(dependency, "depends_on")
    if hash_source is not None:
        nonempty_string(hash_source, "demand_tape_hash_from")
    if demand_mode == "record" and (dependency is not None or hash_source is not None):
        raise ValueError("record: producer не может иметь dependency")
    if demand_mode == "fixed_replay" and not dependency:
        raise ValueError("fixed_replay: требуются depends_on producer")
    nonempty_string(values["data"], "data")
    weights = values["wp_dist"]
    if not isinstance(weights, list) or not 1 <= len(weights) <= 15:
        raise ValueError("wp_dist: ожидается от 1 до 15 весов")
    if any(type(w) not in (int, float) or not math.isfinite(w) or w < 0 for w in weights):
        raise ValueError("wp_dist: веса должны быть конечными и неотрицательными")
    if not math.isfinite(sum(weights)) or sum(weights) <= 0:
        raise ValueError("wp_dist: сумма весов должна быть конечной и положительной")


def config_bytes(values: dict[str, Any]) -> bytes:
    # Плоский контракт C++ содержит только числа, строки, bool и массив чисел.
    def scalar(value: Any) -> str:
        if type(value) is bool:
            return "true" if value else "false"
        if isinstance(value, str):
            return json.dumps(value, ensure_ascii=False)
        if isinstance(value, list):
            return "[" + ", ".join(scalar(item) for item in value) + "]"
        return repr(value)

    return "".join(
        f"{key} = {scalar(values[key])}\n"
        for key in sorted(values) if values[key] is not None
    ).encode("utf-8")


def validate_dependencies(runs: list[dict[str, Any]]) -> None:
    names = {run["name"] for run in runs}
    for run in runs:
        dependency = run.get("depends_on")
        if dependency is not None and dependency not in names:
            raise ValueError(f"{run['name']}.depends_on: неизвестный запуск {dependency}")
        if run["demand_mode"] == "fixed_replay" and dependency != run.get("demand_tape_hash_from"):
            raise ValueError(f"{run['name']}: источник хеша должен совпадать с depends_on")
    state: dict[str, int] = {}
    by_name = {run["name"]: run for run in runs}

    def visit(name: str) -> None:
        if state.get(name) == 1:
            raise ValueError(f"Циклическая зависимость вокруг {name}")
        if state.get(name) == 2:
            return
        state[name] = 1
        dependency = by_name[name].get("depends_on")
        if dependency:
            visit(dependency)
        state[name] = 2

    for name in names:
        visit(name)


def topological_runs(runs: list[dict[str, Any]]) -> list[dict[str, Any]]:
    by_name = {run["name"]: run for run in runs}
    ordered: list[dict[str, Any]] = []
    visited: set[str] = set()

    def visit(run: dict[str, Any]) -> None:
        if run["name"] in visited:
            return
        dependency = run.get("depends_on")
        if dependency:
            visit(by_name[dependency])
        visited.add(run["name"])
        ordered.append(run)

    for run in runs:
        visit(run)
    return ordered


def check_tape_capability(binary: Path) -> None:
    try:
        result = subprocess.run([str(binary), "--help"], capture_output=True,
                                text=True, check=False, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise ValueError(f"tape capability preflight не выполнен: {error}") from error
    advertised = f"{result.stdout}\n{result.stderr}"
    missing = [token for token in TAPE_CAPABILITY_TOKENS if token not in advertised]
    if result.returncode != 0 or missing:
        details = ", ".join(missing) if missing else f"код {result.returncode}"
        raise ValueError(f"binary не рекламирует tape capability: {details}; запуск остановлен")


def tape_metadata_error(run: dict[str, Any], metrics_path: Path,
                        producer: dict[str, Any] | None = None) -> str | None:
    mode = run["demand_mode"]
    if mode == "closed_loop":
        return None
    tape_path = Path(run["demand_tape"])
    if not tape_path.is_file():
        return f"{mode}: demand_tape отсутствует: {tape_path}"
    try:
        metrics = json.loads(metrics_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        return f"{mode}: не прочитаны metrics для provenance: {error}"
    tape_hash = metrics.get("demand_tape_hash")
    actual_hash = sha256(tape_path.read_bytes())
    if not isinstance(tape_hash, str) or len(tape_hash) != 64 or tape_hash != actual_hash:
        return f"{mode}: demand_tape_hash не совпадает с SHA-256 exact bytes tape"
    metadata = metrics.get("demand_tape")
    if not isinstance(metadata, dict) or metadata.get("schema_version") != 1:
        return f"{mode}: отсутствует demand_tape.schema_version=1"
    for field in ("loaded_events", "recorded_events", "due_events", "dispatched_events",
                  "pending_backlog_events", "rejected_events"):
        value = metadata.get(field)
        if type(value) is not int or value < 0:
            return f"{mode}: demand_tape.{field} должен быть неотрицательным целым"
    if metadata["rejected_events"] != 0:
        return f"{mode}: demand_tape.rejected_events должен быть 0"
    if mode == "fixed_replay":
        producer_hash = producer.get("demand_tape_hash") if producer else None
        if not isinstance(producer_hash, str) or producer_hash != actual_hash:
            return "fixed_replay: hash producer не совпадает с фактическим tape"
        if metrics.get("demand_tape_hash") != producer_hash:
            return "fixed_replay: JSON tape hash не совпадает с producer"
        if metrics.get("diurnal_profile_enabled") is not False:
            return "fixed_replay: diurnal_profile_enabled должен быть false"
        if metadata["loaded_events"] < metadata["due_events"]:
            return "fixed_replay: loaded_events меньше due_events"
        if metadata["dispatched_events"] + metadata["pending_backlog_events"] + metadata["rejected_events"] != metadata["due_events"]:
            return "fixed_replay: due_events не равен dispatched + pending + rejected"
        if metrics.get("metrics", {}).get("demand_requested") != metadata["due_events"]:
            return "fixed_replay: metrics.demand_requested не равен due_events"
    elif mode == "record":
        if metrics.get("demand_mode") != "record":
            return "record: metrics demand_mode не подтверждён"
    return None


def load_suite(path: Path) -> tuple[dict[str, Any], bytes, list[dict[str, Any]]]:
    source = path.read_bytes()
    scenario = tomllib.loads(source.decode("utf-8"))
    check_keys(scenario, {"experiment", "defaults", "runs"}, "сценарий")
    experiment = scenario.get("experiment", {})
    check_keys(experiment, {"name", "root", "binary", "output_dir", "repeats"}, "experiment")
    for key in ("name", "root", "binary", "output_dir"):
        if key in experiment:
            nonempty_string(experiment[key], f"experiment.{key}")
    repeats = positive_integer(experiment.get("repeats", 1), "experiment.repeats")
    root = resolve_path(experiment.get("root", "."), path.parent)
    defaults = scenario.get("defaults", {})
    allowed_values = set(RUN_DEFAULTS) | RUN_EXTRA_KEYS | {"policy"}
    check_keys(defaults, allowed_values, "defaults")
    validate_values({**RUN_DEFAULTS, **defaults})
    raw_runs = scenario.get("runs", [])
    if not isinstance(raw_runs, list) or not raw_runs:
        raise ValueError("В сценарии нет [[runs]]")

    runs = []
    names = set()
    for index, run in enumerate(raw_runs, start=1):
        check_keys(run, allowed_values | {"name", "groups", "repeats"}, f"runs[{index}]")
        name = nonempty_string(run.get("name"), f"runs[{index}].name")
        if name in names:
            raise ValueError(f"Повторяющийся name: {name}")
        names.add(name)
        groups = run.get("groups", [])
        if not isinstance(groups, list):
            raise ValueError(f"{name}.groups: ожидается массив строк")
        for group in groups:
            nonempty_string(group, f"{name}.groups")
        explicit = {**defaults, **{key: value for key, value in run.items() if key in allowed_values}}
        values = {**RUN_DEFAULTS, **explicit}
        validate_values(values)
        demand_mode = values.pop("demand_mode", "closed_loop")
        demand_tape = values.pop("demand_tape", None)
        depends_on = values.pop("depends_on", None)
        hash_source = values.pop("demand_tape_hash_from", None)
        if demand_tape is not None:
            demand_tape = str(resolve_path(demand_tape, root))
        if demand_mode != "closed_loop":
            values["demand_mode"] = demand_mode
            values["demand_tape"] = demand_tape
        values["data"] = str(resolve_path(values["data"], root))
        repeat_count = positive_integer(run.get("repeats", repeats), f"{name}.repeats")
        if demand_mode != "closed_loop" and repeat_count != 1:
            raise ValueError(f"{name}: tape record/fixed_replay допускает только repeats=1")
        runs.append({"name": name, "groups": sorted(set(groups)), "values": values,
                     "repeats": repeat_count,
                     "demand_mode": demand_mode, "demand_tape": demand_tape,
                     "depends_on": depends_on, "demand_tape_hash_from": hash_source or depends_on})
    validate_dependencies(runs)
    return {**experiment, "root": root, "name": experiment.get("name", path.stem)}, source, runs


def select_runs(runs: list[dict[str, Any]], names: list[str] | None,
                groups: list[str] | None) -> list[dict[str, Any]]:
    selected_names = set(names or [])
    selected_groups = set(groups or [])
    unknown_names = selected_names - {run["name"] for run in runs}
    unknown_groups = selected_groups - {group for run in runs for group in run["groups"]}
    if unknown_names or unknown_groups:
        raise ValueError(
            f"Неизвестный отбор: names={sorted(unknown_names)}, groups={sorted(unknown_groups)}"
        )
    selected = [run for run in runs
                if (not selected_names or run["name"] in selected_names)
                and (not selected_groups or selected_groups.intersection(run["groups"]))]
    if not selected:
        raise ValueError("Отбор не выбрал ни одного запуска")
    selected_names_set = {run["name"] for run in selected}
    missing_dependencies = {
        run["depends_on"] for run in selected
        if run.get("depends_on") and run["depends_on"] not in selected_names_set
    }
    if missing_dependencies:
        raise ValueError(
            "Отбор исключил зависимости: " + ", ".join(sorted(missing_dependencies))
        )
    return topological_runs(selected)


def git_state(root: Path) -> dict[str, Any]:
    def git(*arguments: str) -> str | None:
        try:
            result = subprocess.run(
                ["git", "-C", str(root), *arguments], capture_output=True,
                text=True, check=False, timeout=5,
            )
            return result.stdout.strip() if result.returncode == 0 else None
        except (OSError, subprocess.TimeoutExpired):
            return None

    revision = git("rev-parse", "HEAD")
    status = git("status", "--porcelain") if revision else None
    return {"git_revision": revision, "git_dirty": None if status is None else bool(status)}


def execute(command: list[str], cwd: Path, stdout_path: Path, stderr_path: Path,
            label: str) -> tuple[int | None, str | None]:
    done = threading.Event()
    started = time.monotonic()

    def heartbeat() -> None:
        while not done.wait(HEARTBEAT_SECONDS):
            print(f"{label}: выполняется, прошло {time.monotonic() - started:.1f} с", flush=True)

    with stdout_path.open("x", encoding="utf-8") as stdout, stderr_path.open("x", encoding="utf-8") as stderr:
        try:
            process = subprocess.Popen(command, cwd=cwd, stdout=stdout, stderr=stderr)
        except OSError as error:
            stderr.write(f"Ошибка exec: {error}\n")
            return None, f"exec: {error}"
        reporter = threading.Thread(target=heartbeat, daemon=True)
        reporter.start()
        try:
            return process.wait(), None
        except KeyboardInterrupt:
            # Завершаем только собственный дочерний процесс, затем сохраняем манифест.
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            return process.returncode, "Серия прервана пользователем"
        finally:
            done.set()
            reporter.join()


def read_metrics(path: Path) -> dict[str, Any]:
    def invalid_constant(value: str) -> None:
        raise ValueError(f"неконечное число {value}")

    def finite_float(value: str) -> float:
        number = float(value)
        if not math.isfinite(number):
            raise ValueError(f"неконечное число {value}")
        return number

    metrics = json.loads(path.read_text(encoding="utf-8"),
                         parse_constant=invalid_constant, parse_float=finite_float)
    if not isinstance(metrics, dict) or not metrics:
        raise ValueError("ожидается непустой объект JSON")
    return metrics


def validate_metrics(path: Path, expected: dict[str, Any] | None = None) -> str | None:
    try:
        metrics = read_metrics(path)
        if expected:
            checks = {
                "policy": expected["policy"], "seed": expected["seed"],
                "duration_sec": expected["duration"], "dt_sec": expected["dt"],
                "agents_configured": expected["agents"], "asf": expected["asf"],
                "forecast_mode": expected["forecast_mode"], "demand_mode": expected["demand_mode"],
            }
            for field, expected_value in checks.items():
                if metrics.get(field) != expected_value:
                    return f"metrics: {field} не совпадает с effective config"
            actual = metrics.get("actual_sim_time_sec")
            if actual != expected["duration"]:
                return "metrics: actual_sim_time_sec не совпадает с duration"
    except (OSError, ValueError) as error:
        return f"metrics: {error}"
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, type=Path, help="TOML-сценарий серии; путь от cwd")
    parser.add_argument("--binary", type=Path, help="Путь к C++ бинарнику от cwd")
    parser.add_argument("--output", type=Path, help="Каталог результатов от cwd")
    parser.add_argument("--only", action="append", help="name запуска; можно повторять")
    parser.add_argument("--group", action="append", help="Группа запусков; можно повторять")
    parser.add_argument("--dry-run", action="store_true", help="План без запуска и создания файлов")
    args = parser.parse_args(argv)

    scenario_path = args.config.resolve()
    experiment, source, runs = load_suite(scenario_path)
    selected = select_runs(runs, args.only, args.group)
    root = experiment["root"]
    if not root.is_dir():
        raise ValueError(f"experiment.root не существует: {root}")
    binary = resolve_path(args.binary, Path.cwd()) if args.binary else resolve_path(
        experiment.get("binary", "simulation_benchmark"), root)
    output = resolve_path(args.output, Path.cwd()) if args.output else resolve_path(
        experiment.get("output_dir", "results"), root)
    total = sum(run["repeats"] for run in selected)
    if args.dry_run:
        for run in selected:
            command = [str(binary), "--config", str(output / "<run_id>" / "effective.toml")]
            tape = run.get("demand_tape") or "-"
            dependency = run.get("depends_on") or "-"
            hash_source = run.get("demand_tape_hash_from") or "-"
            capability = "required" if run["demand_mode"] != "closed_loop" else "not_required"
            print(f"{run['name']}: группы={run['groups']}, повторов={run['repeats']}, "
                  f"policy={run['values']['policy']}, forecast_mode={run['values']['forecast_mode']}, "
                  f"demand_mode={run['demand_mode']}, demand_tape={tape}, depends_on={dependency}, "
                  f"tape_hash_from={hash_source}, capability={capability}, seed={run['values']['seed']}, "
                  f"data={run['values']['data']}\n  {shlex.join(command)}")
        print(f"План: {total} прогонов; файлы и реестр не создавались", flush=True)
        return 0

    if not args.dry_run and any(run["demand_mode"] != "closed_loop" for run in selected):
        check_tape_capability(binary)
        for run in selected:
            if run["demand_mode"] == "record" and Path(run["demand_tape"]).exists():
                raise ValueError(f"record: demand_tape уже существует, перезапись запрещена: {run['demand_tape']}")
    output.mkdir(parents=True, exist_ok=True)
    manifest_path = output / "run_manifest.jsonl"
    provenance = git_state(root)
    failures = 0
    index = 0
    completed_by_name: dict[str, dict[str, Any]] = {}
    for run in selected:
        for repeat in range(1, run["repeats"] + 1):
            index += 1
            # mkdir без exist_ok исключает перезапись даже при коллизии UUID.
            run_id = uuid.uuid4().hex
            run_dir = output / run_id
            run_dir.mkdir()
            source_snapshot = run_dir / "source-suite.toml"
            source_snapshot.write_bytes(source)
            config_path = run_dir / "effective.toml"
            metrics_path = run_dir / "metrics.json"
            stdout_path = run_dir / "stdout.log"
            stderr_path = run_dir / "stderr.log"
            values = {**run["values"], "json": str(metrics_path)}
            if run["demand_mode"] == "fixed_replay":
                producer = completed_by_name.get(run["depends_on"])
                producer_hash = producer.get("demand_tape_hash") if producer else None
                if not isinstance(producer_hash, str):
                    error = f"fixed_replay: producer {run['depends_on']} не завершён с валидным tape hash"
                    record = {"schema_version": 1, "run_id": run_id, "experiment_id": experiment["name"],
                              "run_name": run["name"], "groups": run["groups"], "repeat": repeat,
                              "repeat_count": run["repeats"], "policy": run["values"]["policy"],
                              "forecast_mode": run["values"]["forecast_mode"], "demand_mode": run["demand_mode"],
                              "demand_tape_enabled": True, "demand_tape_hash": None,
                              "depends_on": run["depends_on"], "error": error, "status": "blocked"}
                    print(f"[{index}/{total}] {run['name']}: ОШИБКА: {error}", flush=True)
                    with manifest_path.open("a", encoding="utf-8") as manifest:
                        manifest.write(json.dumps(record, ensure_ascii=False) + "\n")
                    failures += 1
                    continue
                actual_hash = sha256(Path(run["demand_tape"]).read_bytes())
                if actual_hash != producer_hash:
                    raise ValueError(f"fixed_replay: tape изменился после producer {run['depends_on']}")
            payload = config_bytes(values)
            config_path.write_bytes(payload)
            command = [str(binary), "--config", str(config_path)]
            record = {
                "schema_version": 1, "run_id": run_id, "experiment_id": experiment["name"],
                "run_name": run["name"], "groups": run["groups"], "repeat": repeat,
                "repeat_count": run["repeats"],
                "policy": values["policy"], "forecast_mode": values["forecast_mode"],
                "demand_mode": run["demand_mode"], "demand_tape_enabled": run["demand_mode"] != "closed_loop",
                "demand_tape_hash": None, "demand_tape": {"path": run.get("demand_tape"),
                    "producer_run_id": None, "producer_manifest_path": None},
                "dependency": {"depends_on": run.get("depends_on"), "status": "satisfied" if not run.get("depends_on") else "pending"},
                "binary_sha256": sha256(binary.read_bytes()) if binary.is_file() else None,
                "metrics_sha256": None,
                "source_config_path": str(scenario_path), "source_config_sha256": sha256(source),
                "source_snapshot_path": str(source_snapshot), "run_dir": str(run_dir),
                "config_path": str(config_path), "config_sha256": sha256(payload),
                "effective_config": values, "command": command, "cwd": str(root),
                **provenance, "started_at": utc_now(), "finished_at": None,
                "elapsed_sec": None, "exit_code": None, "status": "running", "error": None,
                "stdout_path": str(stdout_path), "stderr_path": str(stderr_path),
                "metrics_path": str(metrics_path),
            }
            own_manifest = run_dir / "manifest.json"
            own_manifest.write_text(json.dumps(record, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            label = f"[{index}/{total}] {run['name']} повтор {repeat}/{run['repeats']}"
            print(f"{label}: {shlex.join(command)}", flush=True)
            started = time.monotonic()
            exit_code, error = execute(command, root, stdout_path, stderr_path, label)
            if exit_code not in (None, 0) and error is None:
                error = f"Дочерний процесс завершился с кодом {exit_code}"
            if error is None:
                expected_metrics = {**values, "demand_mode": run["demand_mode"]} if run["demand_mode"] != "closed_loop" else None
                error = validate_metrics(metrics_path, expected_metrics)
            if error is None and run["demand_mode"] != "closed_loop":
                producer = completed_by_name.get(run.get("depends_on"))
                error = tape_metadata_error(run, metrics_path, producer)
                if error is None:
                    metrics = json.loads(metrics_path.read_text(encoding="utf-8"))
                    record["demand_tape_hash"] = metrics.get("demand_tape_hash")
                    record["demand_tape"] = {**record["demand_tape"],
                        "input_sha256": record["demand_tape_hash"],
                        "output_sha256": record["demand_tape_hash"]}
                    if producer:
                        record["demand_tape"]["producer_run_id"] = producer.get("run_id")
                        record["demand_tape"]["producer_manifest_path"] = str(Path(producer["run_dir"]) / "manifest.json")
                        record["dependency"] = {"depends_on": run.get("depends_on"), "status": "satisfied"}
            record.update(
                finished_at=utc_now(), elapsed_sec=time.monotonic() - started,
                exit_code=exit_code, status="failed" if error else "completed", error=error,
            )
            if metrics_path.is_file():
                record["metrics_sha256"] = sha256(metrics_path.read_bytes())
            own_manifest.write_text(json.dumps(record, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            with manifest_path.open("a", encoding="utf-8") as manifest:
                manifest.write(json.dumps(record, ensure_ascii=False) + "\n")
            if record["status"] == "completed":
                completed_by_name[run["name"]] = record
            failures += bool(error)
            print(f"{label}: {'ОШИБКА: ' + error if error else 'готово'}", flush=True)
            if error == "Серия прервана пользователем":
                return 130
    print(f"Реестр: {manifest_path}; ошибок: {failures}/{total}", flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as error:
        print(f"Ошибка запуска серии: {error}", file=sys.stderr)
        raise SystemExit(2)
