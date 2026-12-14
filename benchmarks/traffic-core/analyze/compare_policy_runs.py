#!/usr/bin/env python3
"""Честное сопоставление двух прогонов Oracle и архивных измерений маршрутизаторов.

Анализатор ничего не запускает: читает JSON и все stats_summary*.txt, сохраняет
summary.json, metrics.csv и автономные dashboard_A/B/V.html.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import html
import json
import math
import statistics
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


# Один перечень задаёт единицы и расположение показателей во всех трёх отчётах.
METRICS = [
    ("completed_travel_time_sec", "metrics.completed_travel_time_sec", "Время завершённых поездок", "агент·с", "Время"),
    ("completed_travel_time_sq_sec2", "metrics.completed_travel_time_sq_sec2", "Сумма квадратов времени завершённых поездок", "агент·с²", "Время"),
    ("completed_trip_count", "metrics.completed_trip_count", "Число завершённых поездок для среднего времени", "поездок", "Время"),
    ("active_travel_time_sec", "metrics.active_travel_time_sec", "Накопленное время незавершённых начатых поездок", "агент·с", "Время"),
    ("total_travel_time_sec", "metrics.total_travel_time_sec", "Время всех начатых поездок", "агент·с", "Время"),
    ("external_wait_time_sec", "metrics.external_wait_time_sec", "Ожидание до начала поездки", "агент·с", "Время"),
    ("demand_time_sec", "metrics.demand_time_sec", "Время всего спроса в пределах горизонта", "агент·с", "Время"),
    ("time_accounting_error_sec", "metrics.time_accounting_error_sec", "Ошибка учёта времени из JSON", "агент·с", "Время"),
    ("demand_requested", "metrics.demand_requested", "Запрошенные поездки", "поездок", "Спрос"),
    ("demand_unresolved", "metrics.demand_unresolved", "Неразрешённый спрос", "поездок", "Спрос"),
    ("routes_started", "metrics.routes_started", "Начатые поездки", "поездок", "Спрос"),
    ("routes_completed", "metrics.routes_completed", "Завершённые поездки", "поездок", "Спрос"),
    ("routes_unfinished", "metrics.routes_unfinished", "Незавершённые начатые поездки", "поездок", "Спрос"),
    ("pending_route_agents", "metrics.pending_route_agents", "Ожидающие ответа маршрутизатора", "агентов", "Спрос"),
    ("driving_agents", "metrics.driving_agents", "Движущиеся агенты", "агентов", "Спрос"),
    ("rerouting_agents", "metrics.rerouting_agents", "Агенты на перестроении маршрута", "агентов", "Спрос"),
    ("waiting_spawn_agents", "metrics.waiting_spawn_agents", "Ожидающие выпуска", "агентов", "Спрос"),
    ("waiting_admission_agents", "metrics.waiting_admission_agents", "Ожидающие допуска в сеть на конец", "агентов", "Спрос"),
    ("peak_waiting_admission_agents_sampled", "metrics.peak_waiting_admission_agents_sampled", "Выборочный максимум ожидания допуска", "агентов", "Спрос"),
    ("waiting_admission_agent_sec_sampled", "metrics.waiting_admission_agent_sec_sampled", "Выборочный интеграл ожидания допуска", "агент·с", "Спрос"),
    ("virtual_buffer_agents", "metrics.virtual_buffer_agents", "Агенты в виртуальном буфере на конец", "агентов", "Спрос"),
    ("peak_virtual_buffer_agents_sampled", "metrics.peak_virtual_buffer_agents_sampled", "Выборочный максимум виртуального буфера", "агентов", "Спрос"),
    ("virtual_buffer_agent_sec_sampled", "metrics.virtual_buffer_agent_sec_sampled", "Выборочный интеграл виртуального буфера", "агент·с", "Спрос"),
    ("queue_agents", "metrics.queue_agents", "Агенты в очередях на конец", "агентов", "Спрос"),
    ("peak_queue_agents_sampled", "metrics.peak_queue_agents_sampled", "Выборочный максимум очереди", "агентов", "Спрос"),
    ("queue_agent_sec_sampled", "metrics.queue_agent_sec_sampled", "Выборочный интеграл очереди", "агент·с", "Спрос"),
    ("routes_computed", "metrics.routes_computed", "Вычисленные маршруты", "маршрутов", "Маршрутизатор"),
    ("routes_succeeded", "metrics.routes_succeeded", "Успешные ответы маршрутизатора", "маршрутов", "Маршрутизатор"),
    ("routes_failed", "metrics.routes_failed", "Неуспешные ответы маршрутизатора", "маршрутов", "Маршрутизатор"),
    ("routes_discarded", "metrics.routes_discarded", "Отброшенные ответы маршрутизатора", "маршрутов", "Маршрутизатор"),
    ("routes_stale", "metrics.routes_stale", "Устаревшие ответы маршрутизатора", "маршрутов", "Маршрутизатор"),
    ("profiled_routes", "metrics.profiled_routes", "Маршруты с профилированием", "маршрутов", "Маршрутизатор"),
    ("visited_nodes", "metrics.visited_nodes", "Суммарно посещённые вершины", "вершин", "Маршрутизатор"),
    ("route_cycles", "metrics.route_cycles", "Суммарные затраты поиска", "тактов CPU", "Маршрутизатор"),
    ("route_time_avg_ms", "runtime.route_time_avg_us", "Среднее время вычисления маршрута", "мс", "Маршрутизатор"),
    ("route_time_max_ms", "runtime.route_time_max_us", "Максимальное время вычисления маршрута", "мс", "Маршрутизатор"),
    ("route_qps", "runtime.route_qps", "Пропускная способность маршрутизатора", "маршрутов/с", "Маршрутизатор"),
    ("route_observation_wall_sec", "runtime.route_observation_wall_sec", "Полный интервал наблюдения маршрутизатора", "с", "Маршрутизатор"),
    ("tti", "metrics.tti", "TTI к исходному маршруту (модельная оценка)", "отношение", "Состояние сети"),
    ("tti_sample_count", "metrics.tti_sample_count", "Число образцов TTI", "поездок", "Состояние сети"),
    ("tti_sum", "metrics.tti_sum", "Сумма индивидуальных TTI", "отношение", "Состояние сети"),
    ("tti_sq_sum", "metrics.tti_sq_sum", "Сумма квадратов индивидуальных TTI", "отношение²", "Состояние сети"),
    ("max_occupancy_conservation_error", "metrics.max_occupancy_conservation_error", "Выборочный максимум глобальной ошибки занятости", "агентов", "Состояние сети"),
    ("initial_over_jam_edges", "metrics.initial_over_jam_edges", "Рёбра сверх предела затора при инициализации", "рёбер", "Состояние сети"),
    ("max_edge_occupancy_conservation_error_l1", "metrics.max_edge_occupancy_conservation_error_l1", "Выборочный максимум суммы модулей ошибок занятости по рёбрам", "агентов", "Состояние сети"),
    ("max_invalid_physical_edge_agents", "metrics.max_invalid_physical_edge_agents", "Выборочный максимум физических агентов с недопустимым ребром", "агентов", "Состояние сети"),
    ("max_edge_queue_conservation_error_l1", "metrics.max_edge_queue_conservation_error_l1", "Выборочный максимум суммы ошибок очередей по рёбрам", "агентов", "Состояние сети"),
    ("max_over_jam_edges_sampled", "metrics.max_over_jam_edges_sampled", "Выборочный максимум рёбер сверх предела затора", "рёбер", "Состояние сети"),
    ("teleported_jam_count", "metrics.teleported_jam_count", "Переносы при заторе", "событий", "Состояние сети"),
    ("edges_crossed", "metrics.edges_crossed", "Переходы между рёбрами, если достоверно измерены", "переходов", "Состояние сети"),
    ("transition_candidates_last_substep_sum", "metrics.transition_candidates_last_substep_sum", "Кандидаты перехода последнего подшага, не пересечённые рёбра", "кандидатов", "Состояние сети"),
    ("edge_load_max", "edge_load.max", "Максимальная историческая загрузка ребра", "доля ёмкости", "Состояние сети"),
    ("edge_load_p99", "edge_load.p99", "P99 исторических максимумов загрузки", "доля ёмкости", "Состояние сети"),
    ("edge_load_p95", "edge_load.p95", "P95 исторических максимумов загрузки", "доля ёмкости", "Состояние сети"),
    ("edge_load_p90", "edge_load.p90", "P90 исторических максимумов загрузки", "доля ёмкости", "Состояние сети"),
    ("init_sec", "runtime.init_sec", "Инициализация", "с", "Выполнение"),
    ("warmup_sec", "runtime.warmup_sec", "Прогрев", "с", "Выполнение"),
    ("simulation_wall_sec", "runtime.simulation_wall_sec", "Время цикла симуляции по часам", "с", "Выполнение"),
    ("process_cpu_sec", "runtime.process_cpu_sec", "Процессорное время процесса", "с CPU", "Выполнение"),
    ("simulation_speed", "runtime.simulation_speed", "Скорость симуляции", "модельных с/с", "Выполнение"),
    ("tick_tps", "runtime.tick_tps", "Шаги симуляции", "шагов/с", "Выполнение"),
    ("peak_rss_mib", "runtime.peak_rss_kb", "Пиковая резидентная память процесса", "МиБ", "Выполнение"),
    ("field_update_count", "oracle.field_update_count", "Перестроения поля Oracle", "обновлений", "Выполнение"),
    ("field_update_time_us", "oracle.field_update_time_us", "Суммарное время обновления поля", "мкс", "Выполнение"),
    ("field_last_update_time_us", "oracle.field_last_update_time_us", "Время последнего обновления поля", "мкс", "Выполнение"),
]
ARCHIVE_METRICS = {
    "Mean Time": ("route_time_avg_ms", "Среднее время маршрута", "мс"),
    "QPS": ("route_qps", "Пропускная способность", "маршрутов/с"),
    "Mean Visited Nodes": ("mean_visited_nodes", "Посещённые вершины", "вершин"),
    "Mean Queue Ops (Push+Pop)": ("mean_queue_ops", "Операции очереди", "операций"),
    "Mean Push Cycles": ("mean_push_cycles", "Добавление в очередь", "тактов CPU"),
    "Mean Pop Cycles": ("mean_pop_cycles", "Извлечение из очереди", "тактов CPU"),
    "Mean Queue Overhead": ("mean_queue_overhead_pct", "Затраты очереди", "%"),
    "Mean Relative Error (MRE)": ("mean_relative_error_pct", "MRE", "%"),
    "Max Relative Error (MaxRE)": ("max_relative_error_pct", "MaxRE", "%"),
    "Exact Match Rate (EMR)": ("exact_match_rate_pct", "EMR", "%"),
}
PAIR_FIELDS = (
    "seed", "initial_demand_hash", "agents_configured", "asf", "duration_sec",
    "dt_sec", "acceleration", "diurnal_profile_enabled", "chaos_percent", "data_path", "deadlock.enabled",
    "build.router_threads", "build.router_cores", "build.openmp_max_threads", "build.profiling",
    "deadlock.mode", "deadlock.time_to_teleport_sec", "deadlock.min_virtual_speed_mps",
    "deadlock.meso_jam_threshold_pct", "actual_sim_time_sec", "interrupted",
)
OPTIONAL_PAIR_FIELDS = (
    "wp_dist", "oracle.field_update_interval_sec", "schema_version", "synthetic",
    "forecast_mode", "demand_mode", "demand_tape_enabled",
    "forecast.horizon_slots", "forecast.slot_width_sec", "forecast.semantics",
    "forecast.live_occupancy_separate", "forecast.has_time_axis",
)
RATIO_SPECS = (
    ("operational_ue_so_total_travel_time_ratio", "total_travel_time_sec",
     "operational UE/SO — время всех начатых поездок"),
    ("operational_ue_so_demand_time_ratio", "demand_time_sec",
     "operational UE/SO — время всего спроса в пределах горизонта"),
)
GLOBAL_OCCUPANCY_FIELDS = ("max_occupancy_conservation_error", "initial_over_jam_edges")
EDGE_OCCUPANCY_FIELDS = ("max_edge_occupancy_conservation_error_l1", "max_invalid_physical_edge_agents")
OPTIONAL_INVARIANT_FIELDS = ("max_edge_queue_conservation_error_l1", "max_over_jam_edges_sampled")
# Панели имеют одну вертикальную единицу; число панелей не зависит от наличия данных.
TIME_CHARTS = (
    ("demand_cost", "Стоимость всего спроса и начатых поездок", "агент·с", (
        ("demand_time_sec", "Весь спрос"), ("total_travel_time_sec", "Начатые поездки, TTT")),
     "Главный показатель — накопленное время всего спроса, включая ожидание вне сети. Это не среднее время поездки."),
    ("time_components", "Из чего складывается накопленное время", "агент·с", (
        ("completed_travel_time_sec", "Завершённые поездки"), ("active_travel_time_sec", "Начатые, ещё не завершённые"),
        ("external_wait_time_sec", "Внешнее ожидание до начала")),
     "Внешнее ожидание показано явно: задержка допуска не должна выглядеть как выигрыш TTT. Кривые не являются независимыми затратами."),
    ("trip_ratios", "Накопительные отношения завершённых поездок к исходному маршруту", "отношение", (
        ("tti", "TTI / исходный маршрут"), ("planned_vs_actual_ratio", "Фактическое / начальное плановое")),
     "Накопительные модельно-зависимые отношения завершённых поездок к исходному маршруту; reroute не пересчитывает базу. Это не моментальная скорость и не оценка исполнения обновлённого плана. Без положительного tti_sample_count точки отсутствуют."),
    ("physical_states", "Непересекающиеся текущие состояния", "агентов", (
        ("physical_free_flow_agents", "Физический ACTIVE_FREE_FLOW"), ("physical_queue_agents", "Физический ACTIVE_QUEUE"),
        ("virtual_buffer_agents", "Виртуальный буфер"), ("waiting_admission_agents", "Ожидание допуска")),
     "Показаны линии, не состав населения. Pending и in_queue не добавлены к сумме; finished/not_requested не включены."),
    ("admission_subsets", "Допуск в сеть и пересекающиеся подмножества", "агентов", (
        ("waiting_admission_agents", "Ожидание допуска"), ("pending_route_agents", "Ожидание маршрута, пересекающееся"),
        ("physical_in_queue_agents", "Физические с флагом in_queue")),
     "Эти линии нельзя складывать: pending включает физические перестроения и виртуальный буфер; in_queue — подмножество физических агентов, не синоним ACTIVE_QUEUE."),
    ("trip_counts", "Завершение поездок и неразрешённый спрос", "поездок", (
        ("completed_trips", "Завершено"), ("unfinished_trips", "Начато, не завершено"),
        ("unresolved_demand", "Неразрешённый спрос")),
     "Незавершённый спрос цензурирован концом горизонта. Неразрешённый спрос включает незавершённые начатые поездки; линии не складываются."),
    ("conservation", "Выборочные ошибки занятости и очередей", "агентов", (
        ("occupancy_error", "Глобальная ошибка"), ("edge_occupancy_error_l1", "Ошибка занятости L1 по рёбрам"),
        ("edge_queue_error_l1", "Ошибка очередей L1 по рёбрам")),
     "Нулевые выборочные ошибки не доказывают отсутствие нарушений внутри шага и не сертифицируют всю физику."),
    ("physical_speed", "Скорость физических агентов", "м/с", (
        ("mean_physical_speed_mps", "Средняя скорость"), ("physical_speed_stddev_mps", "Стандартное отклонение")),
     "Моментальная выборка только физических ACTIVE_FREE_FLOW / ACTIVE_QUEUE; без физических агентов нет значения. Это не доверительный интервал."),
    ("teleports", "Накопленные переносы при заторе", "событий", (
        ("teleported_jam_count", "Переносы при заторе"),),
     "События переноса в виртуальный буфер, не число уникальных агентов. Большое число переносов ограничивает физический смысл времени поездки и TTI."),
    ("network_load", "Моментальный максимум загрузки ребра", "доля visual_capacity", (
        ("max_edge_load", "Максимум live / visual_capacity"),),
     "Максимум только по рёбрам с положительной visual_capacity в данную выборку; это не средняя загрузка сети, жёсткое ограничение jam_capacity или исторический максимум из итоговой таблицы. Значение выше 1 означает нагрузку выше visual_capacity, но не само по себе превышение предела затора."),
)
TIME_FIELDS = tuple(dict.fromkeys(["sim_time_sec", "tti_sample_count", "completed_travel_time_sq_sec2",
    "completed_trip_count", "tti_sum", "tti_sq_sum", "over_jam_edges", "teleported_jam_count",
    "used_edges", "max_edge_load"] +
    [field for _identifier, _title, _unit, fields, _note in TIME_CHARTS for field, _label in fields]))
LIMITATIONS = [
    "Сертификация physical_invariants_passed означает только прохождение перечисленных выборочных проверок занятости и начального ограничения затора, а не всех физических инвариантов модели. Даже нулевые ошибки не доказывают корректность движения, времени или переноса агентов.",
    "Глобальная сумма занятости может скрыть компенсацию ошибок разных рёбер. Старые JSON с двумя глобальными показателями поддерживаются; отсутствие per-edge измерений явно отмечено и ограничивает силу проверки. Измерения после выбранных шагов могут не заметить нарушения внутри шага.",
    "SO и UE — обозначения политик стоимости, а не доказанные системный оптимум и равновесие. Эти отношения не являются теоретической ценой анархии.",
    "total_travel_time_sec = completed_travel_time_sec + active_travel_time_sec: учтены только начатые поездки, включая незавершённые до конца горизонта. Поздний выпуск может искусственно уменьшить эту сумму.",
    "demand_time_sec = total_travel_time_sec + external_wait_time_sec: дополнительно учтено ожидание до начала поездки. Незавершённый спрос цензурирован концом горизонта, его будущая стоимость неизвестна.",
    "Виртуальный буфер и переносы при заторе меняют смысл времени и TTI; показатели относятся к данной модели, а не непосредственно к физическим поездкам.",
    "Архив — archival route benchmark: отдельные запросы поиска пути, не симуляция трафика. Спрос, время поездок, TTI и загрузка сети для архива неизвестны: N/A, а не нули.",
    "Миллисекунды и маршруты/с приведены к одинаковым единицам, но контексты измерений различны: архивные запросы против действующего асинхронного маршрутизатора. Новые JSON: route_qps = routes_computed / route_observation_wall_sec, интервал от перед SpawnAgents до Stop включает выпуск, прогрев, цикл и остановку. Старые JSON без этого поля используют время прогрева + цикла симуляции, без выпуска/остановки. Ускорение относительно архива не вычисляется.",
    "При tti_sample_count=0 значения TTI и фактическое/плановое время заменены на null/N/A только в нормализованном представлении: резервное значение 1.0 из движка не является наблюдением. Исходный JSON сохранён без изменения.",
        "Одинаковые initial_demand_hash и seed не доказывают фиксированный спрос. Сопоставимость фиксированного replay требует реально загруженного одинакового demand tape; до появления tape loader сравнение явно остаётся closed_loop.",
        "forecast.has_time_axis=false означает пространственное поле/агрегацию, а не временной ряд. forecast slot metadata описывает отдельные buckets и не превращает их в demand tape.",
    "Квантили загрузки относятся к историческим максимумам на посещённых рёбрах с ненулевой ёмкостью, а не к моментальному распределению по всей сети.",
    "Маркировки TTI и фактическое/плановое относятся к завершённым поездкам и исходному маршруту; reroute не пересчитывает исходную плановую базу. Они модельно-зависимы и не измеряют выполнение нового маршрута.",
    "График max_edge_load — моментальный максимум live / visual_capacity. Значение выше 1 означает нагрузку выше visual_capacity, но не превышение жёсткого jam_capacity.",
    "В часовых прогонах остаются 69–79 начатых, но незавершённых поездок; они цензурированы концом горизонта, а не доказанно зависли навсегда. Последние 60 секунд: прирост завершений +4/+8 в повторах SO и +8/+7 в повторах UE; накопленное active_travel_time_sec нельзя превращать в скорость активности, поскольку оно уменьшается при завершении поездок.",
    "Число завершённых, незавершённых и неразрешённого спроса сравнивается на парном finite horizon. В большинстве остаточные агенты были ACTIVE_FREE_FLOW; нет индивидуального прогресса/маршрутной трассы, поэтому MAX_ROUTE_PATH, циклический путь или конкретное ребро как причина не доказаны.",
]


def get_value(document: dict[str, Any], dotted: str) -> Any:
    value: Any = document
    for part in dotted.split("."):
        if not isinstance(value, dict) or part not in value:
            return None
        value = value[part]
    return value


def number(value: Any) -> bool:
    return type(value) in (int, float) and math.isfinite(value)


def same_value(left: Any, right: Any) -> bool:
    if type(left) is int and type(right) is int:
        return left == right
    if number(left) and number(right):
        return math.isclose(left, right, rel_tol=1e-9, abs_tol=1e-6)
    return type(left) is type(right) and left == right


def source_info(path: Path) -> dict[str, Any]:
    return {"path": str(path.resolve()), "uri": path.resolve().as_uri(),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def read_json(path: Path) -> dict[str, Any]:
    def invalid(value: str) -> None:
        raise ValueError(f"Недопустимое число JSON: {value}")

    def finite_float(value: str) -> float:
        parsed = float(value)
        if not math.isfinite(parsed):
            invalid(value)
        return parsed

    document = json.loads(path.read_text(encoding="utf-8"),
                          parse_constant=invalid, parse_float=finite_float)
    if not isinstance(document, dict) or not document:
        raise ValueError(f"{path}: ожидается непустой объект JSON")
    return document


def normalize_time_series(raw: dict[str, Any]) -> dict[str, Any]:
    samples = raw.get("time_series")
    result = {"status": "missing", "points": [], "issues": [], "invariant_issues": [],
              "sample_count": 0, "interval_min_sec": None, "interval_max_sec": None,
              "declared_interval_sec": raw.get("time_series_sample_interval_sec"),
              "final_physical_free_flow_agents": None, "unresolved_equals_unfinished": False,
              "physical_equals_free_flow": False,
              "final_state": {field: None for field in ("physical_free_flow_agents", "physical_queue_agents", "virtual_buffer_agents", "waiting_admission_agents", "pending_route_agents", "unfinished_trips", "unresolved_demand")},
              "observation": "После прогрева t0 и после внешних шагов; не точные времена событий."}
    if samples is None or samples == []:
        result["issues"].append("time_series отсутствует или пуст: кривые не восстанавливаются из конечных чисел")
        return result
    if not isinstance(samples, list):
        result.update(status="invalid", issues=["time_series должен быть массивом"])
        return result
    previous = None
    points = []
    for index, sample in enumerate(samples):
        stamp = sample.get("sim_time_sec") if isinstance(sample, dict) else None
        if not number(stamp) or stamp < 0 or previous is not None and stamp <= previous:
            result.update(status="invalid", issues=[f"Образец {index}: время должно быть неотрицательным и строго возрастать; весь ряд скрыт"])
            return result
        point = {"sim_time_sec": stamp}
        for field in TIME_FIELDS:
            if field == "sim_time_sec":
                continue
            value = sample.get(field)
            if value is not None and (not number(value) or value < 0):
                result["issues"].append(f"Образец {index}: недопустимое {field}; оставлен пробел")
                value = None
            point[field] = value
        count = point["tti_sample_count"]
        if not number(count) or count <= 0:
            point["tti"] = point["planned_vs_actual_ratio"] = None
        free, queue = point["physical_free_flow_agents"], point["physical_queue_agents"]
        physical = free + queue if number(free) and number(queue) else None
        if physical == 0:
            point["mean_physical_speed_mps"] = point["physical_speed_stddev_mps"] = None
        in_queue = point["physical_in_queue_agents"]
        if number(physical) and number(in_queue) and in_queue > physical:
            result["issues"].append(f"Образец {index}: флаг in_queue превышает число физических агентов")
        unfinished, buffer, unresolved, admission = (point[field] for field in
            ("unfinished_trips", "virtual_buffer_agents", "unresolved_demand", "waiting_admission_agents"))
        # Pending пересекается со статусами: допустим только остаток, не мнимая полная сумма.
        if all(number(value) for value in (physical, buffer, unfinished)):
            residual = unfinished - physical - buffer
            if residual < 0:
                result["issues"].append(f"Образец {index}: несогласованная сумма состояний — physical + VB > unfinished")
            point["unfinished_unclassified_agents"] = residual
        if all(number(value) for value in (unfinished, admission, unresolved)) and unfinished + admission > unresolved:
            result["issues"].append(f"Образец {index}: несогласованная сумма состояний — unfinished + admission > unresolved")
        for field in ("occupancy_error", "edge_occupancy_error_l1", "edge_queue_error_l1", "over_jam_edges"):
            if number(point[field]) and point[field] != 0:
                result["invariant_issues"].append(f"Образец {index}: {field}={point[field]}")
        for total, parts in (("total_travel_time_sec", ("completed_travel_time_sec", "active_travel_time_sec")),
                             ("demand_time_sec", ("total_travel_time_sec", "external_wait_time_sec"))):
            values = [point.get(field) for field in (total, *parts)]
            if all(number(value) for value in values) and not same_value(values[0], sum(values[1:])):
                result["issues"].append(f"Образец {index}: несогласованный учёт времени {total}")
        points.append(point)
        previous = stamp
    intervals = [right["sim_time_sec"] - left["sim_time_sec"] for left, right in zip(points, points[1:])]
    result.update(status="available", points=points, sample_count=len(points),
                  interval_min_sec=min(intervals, default=None), interval_max_sec=max(intervals, default=None))
    if len(points) < 2:
        result["issues"].append("Один образец: показана только точка, не временная кривая")
    declared = result["declared_interval_sec"]
    if declared is not None and (not number(declared) or declared <= 0):
        result["issues"].append("Недопустимый заявленный интервал выборки")
        result["declared_interval_sec"] = None
    return result


def load_run(path: Path, role: str) -> dict[str, Any]:
    raw = read_json(path)
    metrics = {}
    for key, dotted, _label, _unit, _section in METRICS:
        value = get_value(raw, dotted)
        if not number(value):
            value = None
        elif key in ("route_time_avg_ms", "route_time_max_ms"):
            value /= 1000
        elif key == "peak_rss_mib":
            value /= 1024
        metrics[key] = value
    if metrics["tti_sample_count"] == 0:
        # В движке 1.0 может быть резервным значением без единого образца.
        metrics["tti"] = None
        metrics["planned_vs_actual_ratio"] = None
    provenance = {"result": source_info(path)}
    manifest = path.parent / "manifest.json"
    if manifest.is_file():
        provenance["manifest"] = source_info(manifest)
        provenance["manifest_record"] = read_json(manifest)
    return {"kind": "simulation", "role": role, "label": f"Oracle {role.upper()}",
            "policy": raw.get("policy"), "forecast_mode": raw.get("forecast_mode"),
            "demand_mode": raw.get("demand_mode", "closed_loop"),
            "demand_tape_hash": raw.get("demand_tape_hash"),
            "demand_tape": raw.get("demand_tape"),
            "forecast": get_value(raw, "forecast"), "metrics": metrics, "raw": raw,
            "time_series": normalize_time_series(raw), "provenance": provenance}


def parse_archive(path: Path) -> list[dict[str, Any]]:
    source = source_info(path)
    rows: list[dict[str, Any]] = []
    current = None
    lines = path.read_text(encoding="utf-8").splitlines()
    for line_number, line in enumerate(lines, start=1):
        text = line.strip()
        if text.startswith("Algorithm: "):
            algorithm, separator, queue = text.removeprefix("Algorithm: ").partition(", Queue: ")
            if not separator or not algorithm or not queue:
                raise ValueError(f"{path}:{line_number}: некорректный заголовок алгоритма")
            current = {"kind": "archival_route_benchmark", "algorithm": algorithm, "queue": queue,
                       "label": f"{algorithm} / {queue}",
                       "source": {**source, "line_start": line_number, "line_end": line_number},
                       "metrics": {key: None for key, *_ in METRICS}, "reported_metrics": {}}
            rows.append(current)
        elif text and not text.startswith("==="):
            if current is None or ":" not in text:
                raise ValueError(f"{path}:{line_number}: строка вне записи архива")
            label, value = text.split(":", 1)
            parsed = float(value.strip().removesuffix(" ms").removesuffix("%"))
            if not math.isfinite(parsed):
                raise ValueError(f"{path}:{line_number}: неконечное измерение")
            current["reported_metrics"][label] = parsed
            if label in ARCHIVE_METRICS:
                current["metrics"][ARCHIVE_METRICS[label][0]] = parsed
            current["source"]["line_end"] = line_number
    if not rows:
        raise ValueError(f"{path}: нет записей Algorithm/Queue")
    return rows


def load_archives(directory: Path) -> list[dict[str, Any]]:
    paths = sorted(directory.glob("stats_summary*.txt"))
    if not paths:
        raise ValueError(f"{directory}: не найдены stats_summary*.txt")
    return [row for path in paths for row in parse_archive(path)]


def pairing(so: dict[str, Any], ue: dict[str, Any]) -> dict[str, Any]:
    checks = []
    reasons = []
    fields = list(PAIR_FIELDS)
    fields.extend(field for field in OPTIONAL_PAIR_FIELDS
                  if any(get_value(run["raw"], field) is not None for run in (so, ue)))
    edge_checks_required = any(
        field in run["raw"].get("metrics", {})
        for run in (so, ue) for field in EDGE_OCCUPANCY_FIELDS
    )
    optional_checks_required = tuple(field for field in OPTIONAL_INVARIANT_FIELDS
        if any(field in run["raw"].get("metrics", {}) for run in (so, ue)))
    for field in fields:
        left, right = (get_value(run["raw"], field) for run in (so, ue))
        status = "missing" if left is None or right is None else "match" if same_value(left, right) else "mismatch"
        if field in ("initial_demand_hash", "data_path") and (not isinstance(left, str) or not left or not isinstance(right, str) or not right):
            status = "missing_or_invalid"
        if field in ("interrupted", "deadlock.enabled") and (type(left) is not bool or type(right) is not bool):
            status = "missing_or_invalid"
        if status != "match":
            reasons.append(f"{field}: {status}")
        checks.append({"field": field, "so": left, "ue": right, "status": status})
    expected_policies = {"so": "oracle_so", "ue": "oracle_ue"}
    mode_values = [run["raw"].get("demand_mode", "closed_loop") for run in (so, ue)]
    tape_hashes = [run["raw"].get("demand_tape_hash") for run in (so, ue)]
    fixed_demand = (mode_values == ["fixed_replay", "fixed_replay"]
                    and all(isinstance(value, str) and len(value) == 64 for value in tape_hashes)
                    and tape_hashes[0] == tape_hashes[1])
    if fixed_demand:
        for run in (so, ue):
            tape = run["raw"].get("demand_tape")
            if not isinstance(tape, dict) or tape.get("schema_version") != 1:
                reasons.append(f"{run['role']}: demand_tape.schema_version=1 отсутствует")
                continue
            counts = [tape.get(field) for field in ("loaded_events", "recorded_events", "due_events",
                                                     "dispatched_events", "pending_backlog_events", "rejected_events")]
            if any(type(value) is not int or value < 0 for value in counts):
                reasons.append(f"{run['role']}: demand_tape counts недействительны")
            elif tape["rejected_events"] != 0:
                reasons.append(f"{run['role']}: demand_tape.rejected_events != 0")
            elif tape["loaded_events"] != tape["due_events"]:
                reasons.append(f"{run['role']}: loaded_events != due_events")
            elif tape["dispatched_events"] + tape["pending_backlog_events"] != tape["due_events"]:
                reasons.append(f"{run['role']}: dispatch + backlog не равны due_events")
            if get_value(run["raw"], "metrics.demand_requested") != tape.get("due_events"):
                reasons.append(f"{run['role']}: metrics.demand_requested не равен due_events")
            tape_path = tape.get("path")
            if isinstance(tape_path, str) and tape_path:
                path = Path(tape_path)
                if path.is_file():
                    actual_hash = hashlib.sha256(path.read_bytes()).hexdigest()
                    if actual_hash != run["raw"].get("demand_tape_hash"):
                        reasons.append(f"{run['role']}: demand_tape.path SHA-256 не совпадает с JSON hash")
    if any(value == "fixed_replay" for value in mode_values) and not fixed_demand:
        reasons.append("fixed_replay: одинаковый непустой demand_tape_hash и metadata не подтверждены")
    elif not fixed_demand and mode_values != ["closed_loop", "closed_loop"]:
        reasons.append("demand_mode: допускается closed_loop либо проверенный fixed_replay")
    for run, expected in ((so, "so"), (ue, "ue")):
        raw = run["raw"]
        policy = raw.get("policy")
        if policy not in (expected, expected_policies[expected]):
            reasons.append(f"{expected}: неверная или отсутствующая policy")
        forecast_mode = raw.get("forecast_mode")
        if forecast_mode is not None and forecast_mode != "rolling_edge_occupancy":
            reasons.append(f"{expected}: forecast_mode должен быть rolling_edge_occupancy")
        forecast = raw.get("forecast")
        if forecast_mode is not None or forecast is not None:
            for field, expected_value in (("horizon_slots", 32), ("slot_width_sec", 112.5),
                                          ("semantics", "vehicle_seconds_per_slot"),
                                          ("live_occupancy_separate", True), ("has_time_axis", False)):
                actual_value = forecast.get(field) if isinstance(forecast, dict) else None
                if not same_value(actual_value, expected_value):
                    reasons.append(f"{expected}: forecast.{field} не соответствует контракту")
        if get_value(raw, "forecast.has_time_axis") is True:
            reasons.append(f"{expected}: forecast.has_time_axis должен быть false для пространственного поля")
        if raw.get("demand_mode", "closed_loop") != "closed_loop":
            if raw.get("demand_mode") != "fixed_replay" or not fixed_demand:
                reasons.append(f"{expected}: demand_mode не подтверждён fixed replay контрактом")
        if raw.get("policy") not in (None, expected, f"oracle_{expected}"):
            reasons.append(f"{expected}: policy в JSON противоречит роли")
        if get_value(raw, "oracle.cost_mode") not in (None, expected, f"oracle_{expected}"):
            reasons.append(f"{expected}: oracle.cost_mode противоречит роли")
        if raw.get("interrupted") is not False:
            reasons.append(f"{expected}: прогон прерван или interrupted отсутствует")
        actual, duration = raw.get("actual_sim_time_sec"), raw.get("duration_sec")
        if not number(actual) or not number(duration) or actual <= 0 or not same_value(actual, duration):
            reasons.append(f"{expected}: полный заданный горизонт не подтверждён")
        occupancy_fields = GLOBAL_OCCUPANCY_FIELDS + (EDGE_OCCUPANCY_FIELDS if edge_checks_required else ()) + optional_checks_required
        for field in occupancy_fields:
            value = get_value(raw, f"metrics.{field}")
            if not number(value) or value != 0:
                reasons.append(f"{expected}: выборочная проверка занятости {field}={value}, требуется число 0")
        for issue in run["time_series"]["invariant_issues"]:
            reasons.append(f"{expected}: временной ряд нарушает выборочную проверку: {issue}")
        if get_value(raw, "certification.physical_invariants_passed") is False:
            reasons.append(f"{expected}: certification.physical_invariants_passed=false (выборочные проверки)")
        if raw.get("diurnal_profile_enabled") is not True:
            reasons.append(f"{expected}: суточный профиль отключён или не подтверждён")
    return {"comparable": not reasons, "checks": checks, "reasons": reasons,
            "demand_comparison": "closed_loop_capacity_outcome" if mode_values == ["closed_loop", "closed_loop"] else "fixed_replay"}


def accounting_issues(run: dict[str, Any], demand: bool) -> list[str]:
    metrics = run["metrics"]
    keys = ["completed_travel_time_sec", "active_travel_time_sec", "total_travel_time_sec"]
    if demand:
        keys.extend(("external_wait_time_sec", "demand_time_sec"))
    issues = [f"{run['role']}: {key} отсутствует или отрицателен" for key in keys
              if not number(metrics[key]) or metrics[key] < 0]
    reported_error = metrics["time_accounting_error_sec"]
    if not number(reported_error) or abs(reported_error) > 1e-6:
        issues.append(f"{run['role']}: time_accounting_error_sec отсутствует или по модулю больше 1e-6")
    unresolved = metrics["demand_unresolved"]
    if not number(unresolved) or unresolved < 0:
        issues.append(f"{run['role']}: demand_unresolved отсутствует или отрицателен")
    if issues:
        return issues
    if not same_value(metrics["total_travel_time_sec"],
                      metrics["completed_travel_time_sec"] + metrics["active_travel_time_sec"]):
        issues.append(f"{run['role']}: total не равен completed + active")
    if demand and not same_value(metrics["demand_time_sec"],
                                 metrics["total_travel_time_sec"] + metrics["external_wait_time_sec"]):
        issues.append(f"{run['role']}: demand не равен total + external_wait")
    return issues


def run_diagnostics(run: dict[str, Any]) -> dict[str, Any]:
    metrics = run["metrics"]
    unresolved, unfinished = metrics["demand_unresolved"], metrics["routes_unfinished"]
    reported_censored = get_value(run["raw"], "certification.time_censored")
    censored = True if reported_censored is True or any(number(value) and value > 0 for value in (unresolved, unfinished)) else False if unresolved == 0 and unfinished == 0 else None
    requested, completed = metrics["demand_requested"], metrics["routes_completed"]
    edge_checks_present = any(field in run["raw"].get("metrics", {}) for field in EDGE_OCCUPANCY_FIELDS)
    optional_fields = tuple(field for field in OPTIONAL_INVARIANT_FIELDS if field in run["raw"].get("metrics", {}))
    physical_fields = GLOBAL_OCCUPANCY_FIELDS + (EDGE_OCCUPANCY_FIELDS if edge_checks_present else ()) + optional_fields
    physical_values = [metrics[field] for field in physical_fields]
    physical_certification = get_value(run["raw"], "certification.physical_invariants_passed")
    physical_failed = physical_certification is False or bool(run["time_series"]["invariant_issues"]) or any(number(value) and value != 0 for value in physical_values)
    physical_passed = False if physical_failed else None if any(value is None for value in physical_values) else True
    return {
        # Сохраняем старый ключ, но явно ограничиваем смысл наблюдаемыми проверками.
        "physical_invariants_passed": physical_passed,
        "reported_forecast_mode": run["raw"].get("forecast_mode"),
        "demand_mode": run["raw"].get("demand_mode", "closed_loop"),
        "demand_tape_hash": run["raw"].get("demand_tape_hash"),
        "forecast": run["raw"].get("forecast"),
        "physical_checks_basis": "Выборочные проверки занятости и начального предела затора; не все физические инварианты.",
        "reported_physical_checks_basis": get_value(run["raw"], "certification.physical_invariants_basis"),
        "per_edge_checks_present": edge_checks_present,
        **{field: metrics[field] for field in GLOBAL_OCCUPANCY_FIELDS + EDGE_OCCUPANCY_FIELDS + OPTIONAL_INVARIANT_FIELDS},
        **{field: metrics[field] for field in ("waiting_admission_agents", "peak_waiting_admission_agents_sampled", "waiting_admission_agent_sec_sampled")},
        "time_series_status": run["time_series"]["status"],
        "time_series_issues": run["time_series"]["issues"],
        "time_series_invariant_issues": run["time_series"]["invariant_issues"],
        "peak_virtual_buffer_agents_sampled": metrics["peak_virtual_buffer_agents_sampled"],
        "virtual_buffer_agent_sec_sampled": metrics["virtual_buffer_agent_sec_sampled"],
        "peak_queue_agents_sampled": metrics["peak_queue_agents_sampled"],
        "queue_agent_sec_sampled": metrics["queue_agent_sec_sampled"],
        "time_censored": censored, "reported_time_censored": reported_censored,
        "demand_requested": requested, "demand_unresolved": unresolved,
        "routes_unfinished": unfinished,
        "completion_share_of_requested": completed / requested if number(completed) and number(requested) and requested > 0 else None,
        "demand_share_of_configured_agents": requested / run["raw"]["agents_configured"] if number(requested) and number(run["raw"].get("agents_configured")) and run["raw"]["agents_configured"] > 0 else None,
        "teleported_jam_count": metrics["teleported_jam_count"],
        "virtual_buffer_agents_at_end": metrics["virtual_buffer_agents"],
    }


def compare_runs(so: dict[str, Any], ue: dict[str, Any], archives: list[dict[str, Any]],
                 synthetic: bool = False) -> dict[str, Any]:
    pair = pairing(so, ue)
    ratios = {}
    for identifier, metric, label in RATIO_SPECS:
        issues = list(pair["reasons"])
        for run in (so, ue):
            issues.extend(accounting_issues(run, demand=metric == "demand_time_sec"))
        if metric == "demand_time_sec" and pair.get("demand_comparison") != "closed_loop_capacity_outcome":
            requested = [run["metrics"]["demand_requested"] for run in (so, ue)]
            if not all(number(value) and value >= 0 for value in requested) or requested[0] != requested[1]:
                issues.append("Количество запрошенных поездок отсутствует или различается")
        denominator = so["metrics"][metric]
        if not number(denominator) or denominator <= 0:
            issues.append("Знаменатель SO отсутствует или неположителен")
        ratios[identifier] = {
            "label": label, "metric": metric, "numerator": "UE", "denominator": "SO",
            "value": None if issues else ue["metrics"][metric] / denominator,
            "status": "not_comparable" if issues else "finite_horizon_operational",
            "reasons": issues,
            "limitations": "Конечный горизонт; незавершённые поездки цензурированы; не доказательство равновесия или оптимума.",
        }
    synthetic = synthetic or any(run["raw"].get("synthetic") is True or
                                 get_value(run["raw"], "provenance.synthetic") is True for run in (so, ue))
    return {"schema_version": 1, "generated_at": datetime.now(timezone.utc).isoformat(),
            "synthetic": synthetic, "pairing": pair, "ratios": ratios,
            "diagnostics": {run["role"]: run_diagnostics(run) for run in (so, ue)},
            "runs": {"so": so, "ue": ue}, "archives": archives,
            "archive_file_count": len({row["source"]["path"] for row in archives}),
            "archive_row_count": len(archives), "limitations": LIMITATIONS}


def display(value: Any) -> str:
    if value is None:
        return "N/A"
    if type(value) is bool:
        return "да" if value else "нет"
    if number(value):
        return f"{value:,.6g}".replace(",", " ")
    return html.escape(json.dumps(value, ensure_ascii=False) if isinstance(value, (dict, list)) else str(value))


def link(source: dict[str, Any], label: str | None = None) -> str:
    return f'<a href="{html.escape(source["uri"], quote=True)}">{html.escape(label or Path(source["path"]).name)}</a>'


def metric_table(summary: dict[str, Any], roles: list[str], section: str, include_archive: bool) -> str:
    heading = "".join(f"<th>{summary['runs'][role]['label']}</th>" for role in roles)
    if include_archive:
        heading += "<th>Архив маршрутизаторов</th>"
    result = [f'<div class="table-wrap"><table><thead><tr><th>Показатель</th><th>Единица</th>{heading}</tr></thead><tbody>']
    for key, _path, label, unit, group in METRICS:
        if group != section:
            continue
        values = [summary["runs"][role]["metrics"][key] for role in roles]
        # Масштаб одинаков в A/B/V, даже когда UE скрыт на странице B.
        scale = max((summary["runs"][role]["metrics"][key] for role in ("so", "ue")
                     if number(summary["runs"][role]["metrics"][key]) and summary["runs"][role]["metrics"][key] > 0), default=0)
        cells = []
        for value in values:
            bar = f'<span class="bar" style="width:{max(0, value) / scale * 100:.3f}%"></span>' if number(value) and scale else ""
            cells.append(f'<td><span class="value">{display(value)}</span>{bar}</td>')
        if include_archive:
            archive_note = "см. отдельные запросы ниже" if section == "Маршрутизатор" and key in ("route_time_avg_ms", "route_qps") else "N/A"
            cells.append(f'<td class="na">{archive_note}</td>')
        result.append(f"<tr><th>{html.escape(label)}</th><td>{unit}</td>{''.join(cells)}</tr>")
    result.append("</tbody></table></div>")
    return "".join(result)


def archive_tables(archives: list[dict[str, Any]]) -> str:
    sources = dict.fromkeys(row["source"]["path"] for row in archives)
    result = []
    for path in sources:
        rows = [row for row in archives if row["source"]["path"] == path]
        heading = "".join(f"<th>{html.escape(label)}<br><small>{unit}</small></th>" for _key, label, unit in ARCHIVE_METRICS.values())
        result.append(f'<details><summary>{html.escape(Path(path).name)} · {len(rows)} сочетаний алгоритм/очередь</summary>')
        result.append(f'<p>Источник: {link(rows[0]["source"])} · SHA-256 <code>{rows[0]["source"]["sha256"]}</code></p>')
        result.append(f'<div class="table-wrap"><table><thead><tr><th>Алгоритм</th><th>Очередь</th>{heading}</tr></thead><tbody>')
        for row in rows:
            cells = "".join(f"<td>{display(row['metrics'].get(key))}</td>" for key, _label, _unit in ARCHIVE_METRICS.values())
            source = row["source"]
            uri = f"{source['uri']}#L{source['line_start']}-L{source['line_end']}"
            result.append(f'<tr><th><a href="{html.escape(uri, quote=True)}">{html.escape(row["algorithm"])}</a></th><td>{html.escape(row["queue"])}</td>{cells}</tr>')
        result.append("</tbody></table></div></details>")
    return "".join(result)


COLORS = ("#1767a4", "#d26018", "#198064", "#9c3e99", "#96602d", "#646c79", "#ad354b", "#547c23")


def chart_models(summary: dict[str, Any], variant: str) -> list[dict[str, Any]]:
    roles = ["so"] if variant == "B" else ["so", "ue"]
    models = []
    for identifier, title, unit, fields, note in TIME_CHARTS:
        all_series = []
        for role in ("so", "ue"):
            points = summary["runs"][role]["time_series"]["points"]
            for index, (field, label) in enumerate(fields):
                all_series.append({"id": f"{role}.{field}", "role": role, "field": field,
                    "label": f"{role.upper()} · {label}", "color": COLORS[index], "dash": "7 4" if role == "ue" else "",
                    "points": [[point["sim_time_sec"], point.get(field)] for point in points]})
        stamps = [x for series in all_series for x, _y in series["points"]]
        values = [y for series in all_series for _x, y in series["points"] if number(y)]
        models.append({"id": identifier, "title": title, "unit": unit, "note": note, "kind": "time_series",
            "xlabel": "Модельное время, с", "ylabel": unit,
            "x_domain": [min(stamps, default=0), max(stamps, default=1)],
            "y_domain": [0, max(values, default=0) * 1.08 or 1],
            "series": [series for series in all_series if series["role"] in roles]})
    if variant != "V":
        # ECDF описывает набор средних по конфигурациям, а не распределение задержек запросов.
        sources = list(dict.fromkeys(row["source"]["path"] for row in summary["archives"]))
        for key, title, unit in (("route_time_avg_ms", "Среднее время поиска пути", "мс"),
                                 ("route_qps", "Пропускная способность поиска пути", "маршрутов/с")):
            series = []
            for index, path in enumerate(sources):
                rows = [row for row in summary["archives"] if row["source"]["path"] == path and number(row["metrics"].get(key))]
                rows.sort(key=lambda row: row["metrics"][key])
                series.append({"id": f"archive{index}.{key}", "label": f"{Path(path).name} · n={len(rows)}",
                    "color": COLORS[index % len(COLORS)], "dash": "", "points": [
                        [row["metrics"][key], (rank + 1) / len(rows)] for rank, row in enumerate(rows)],
                    "point_labels": [row["label"] for row in rows]})
            values = [x for line in series for x, _y in line["points"]]
            models.append({"id": f"archive_{key}", "kind": "archive_distribution",
                "title": f"Архив · {title}", "unit": unit, "xlabel": f"{title}, {unit}",
                "ylabel": "Доля конфигураций ≤ x", "x_domain": [0, max(values, default=0) * 1.04 or 1],
                "y_domain": [0, 1], "series": series,
                "note": "Эмпирическое распределение средних по сочетаниям алгоритм/очередь, каждый файл отдельно. Не временной ряд и не распределение задержек отдельных запросов; сравнение ускорения с живым маршрутизатором не выполняется."})
    return models


def svg_chart(model: dict[str, Any]) -> str:
    width, height, left, top, plot_width, plot_height = 1080, 455, 105, 35, 940, 265
    xmin, xmax = model["x_domain"]
    ymin, ymax = model["y_domain"]
    if xmax <= xmin:
        xmax = xmin + 1
    if ymax <= ymin:
        ymax = ymin + 1
    def px(value: float) -> float:
        return left + (value - xmin) / (xmax - xmin) * plot_width
    def py(value: float) -> float:
        return top + plot_height - (value - ymin) / (ymax - ymin) * plot_height
    identifier = model["id"]
    result = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" role="img" aria-labelledby="{identifier}-title {identifier}-desc" data-chart="{identifier}" data-x-domain="{xmin},{xmax}" data-y-domain="{ymin},{ymax}">',
        f'<title id="{identifier}-title">{html.escape(model["title"])}</title><desc id="{identifier}-desc">{html.escape(model["note"])}</desc>',
        '<rect width="1080" height="455" fill="var(--card,white)"/>',
        '<g font-family="system-ui,sans-serif" font-size="12" fill="var(--foreground,#17253a)">']
    for tick in range(6):
        x = xmin + (xmax - xmin) * tick / 5
        y = ymin + (ymax - ymin) * tick / 5
        result.append(f'<path d="M {px(x):.3f} {top} V {top + plot_height} M {left} {py(y):.3f} H {left + plot_width}" stroke="var(--border,#dde4ec)" fill="none"/>')
        result.append(f'<text x="{px(x):.3f}" y="{top + plot_height + 22}" text-anchor="middle">{display(x)}</text><text x="{left - 12}" y="{py(y) + 4:.3f}" text-anchor="end">{display(y)}</text>')
    result.append(f'<text x="{left + plot_width / 2}" y="345" text-anchor="middle">{html.escape(model["xlabel"])}</text><text x="{left}" y="20">{html.escape(model["ylabel"])}</text>')
    observed = 0
    for line in model["series"]:
        segments = []
        current = []
        valid = []
        for index, (x, y) in enumerate(line["points"]):
            if not number(y):
                if current:
                    segments.append(current)
                    current = []
                continue
            valid.append((index, x, y))
            current.append((x, y))
        if current:
            segments.append(current)
        observed += len(valid)
        result.append(f'<g data-series="{html.escape(line["id"], quote=True)}" data-point-count="{len(valid)}">')
        for segment in segments:
            if len(segment) > 1:
                if model["kind"] == "archive_distribution":
                    path = f'M {px(segment[0][0]):.3f} {py(0):.3f}' + " ".join(
                        f' H {px(x):.3f} V {py(y):.3f}' for x, y in segment)
                else:
                    path = " ".join(f'{"M" if index == 0 else "L"} {px(x):.3f} {py(y):.3f}' for index, (x, y) in enumerate(segment))
                result.append(f'<path d="{path}" fill="none" stroke="{line["color"]}" stroke-width="2.2" stroke-dasharray="{line["dash"]}"/>')
        # Все точки входят в path; ограничиваем только декоративные маркеры и подсказки.
        marker_step = max(1, math.ceil(len(valid) / 100))
        for marker_index, (index, x, y) in enumerate(valid):
            if model["kind"] != "archive_distribution" and marker_index % marker_step and marker_index != len(valid) - 1:
                continue
            label = line.get("point_labels", [])[index] if line.get("point_labels") else line["label"]
            result.append(f'<circle cx="{px(x):.3f}" cy="{py(y):.3f}" r="2.2" fill="{line["color"]}" data-x="{x}" data-y="{y}"><title>{html.escape(label)}: {display(x)}; {display(y)}</title></circle>')
        result.append('</g>')
    if not observed:
        result.append(f'<text x="{left + plot_width / 2}" y="165" text-anchor="middle" font-size="16">Нет наблюдений — кривая не построена</text>')
    for index, line in enumerate(model["series"]):
        x, y = left + (index % 2) * 470, 374 + (index // 2) * 21
        result.append(f'<path d="M {x} {y - 4} h 28" stroke="{line["color"]}" stroke-width="2.5" stroke-dasharray="{line["dash"]}"/><text x="{x + 36}" y="{y}">{html.escape(line["label"])}</text>')
    result.append('</g></svg>')
    return "".join(result)


def render_charts(summary: dict[str, Any], variant: str) -> str:
    roles = ["so"] if variant == "B" else ["so", "ue"]
    result = ['<section id="charts"><h2>Временные ряды — основные графики</h2><p>Цвет задаёт показатель; SO — сплошная, UE — штриховая линия. Общие шкалы SO/UE сохранены в А/Б/В. Пробелы не интерполируются; видимые отрезки лишь соединяют внешние выборки.</p>']
    if not summary["pairing"]["comparable"]:
        result.append('<div class="warning"><strong>not_comparable</strong> — кривые приведены только для диагностики, парный эффект не установлен.</div>')
    for role in roles:
        series = summary["runs"][role]["time_series"]
        result.append(f'<p><strong>{role.upper()}</strong>: образцов {series["sample_count"]}; фактический интервал {display(series["interval_min_sec"])}…{display(series["interval_max_sec"])} с; заявленный {display(series["declared_interval_sec"])} с. {series["observation"]}</p>')
        if series["issues"]:
            result.append('<div class="warning">' + '<br>'.join(html.escape(issue) for issue in series["issues"]) + '</div>')
    for field, label, unit in (("over_jam_edges", "Рёбра выше jam_capacity в выборках", "рёбер"),
                               ("teleported_jam_count", "Накопленные переносы при заторе", "событий")):
        values = [point[field] for role in roles for point in summary["runs"][role]["time_series"]["points"] if number(point[field])]
        result.append(f'<p>{label}: максимум {display(max(values, default=None))} {unit}. Эти метрики вынесены отдельно и не смешиваются на общей шкале.</p>')
    result.append('</section>')
    for model in chart_models(summary, variant):
        filename = f'chart_{variant}_{model["id"]}.svg'
        result.append(f'<section class="chart-panel" data-kind="{model["kind"]}"><h2>{html.escape(model["title"])}</h2>{svg_chart(model)}<p class="muted">{html.escape(model["note"])}</p><p><a href="{filename}">Сохранённый SVG</a></p></section>')
    return "".join(result)


def export_png(models: list[dict[str, Any]], output: Path, variant: str) -> None:
    try:
        from matplotlib.backends.backend_agg import FigureCanvasAgg
        from matplotlib.figure import Figure
    except ImportError:
        print("PNG не созданы: matplotlib не установлен; SVG доступны полностью.", flush=True)
        return
    for index, model in enumerate(models, start=1):
        print(f"[PNG {variant} {index}/{len(models)}] {model['id']}", flush=True)
        figure = Figure(figsize=(12, 5.4), dpi=150)
        FigureCanvasAgg(figure)
        axes = figure.subplots()
        for line in model["series"]:
            axes.plot([point[0] for point in line["points"]],
                [point[1] if number(point[1]) else math.nan for point in line["points"]],
                label=line["label"], color=line["color"], linestyle="--" if line["dash"] else "-", marker=".", markersize=3,
                drawstyle="steps-post" if model["kind"] == "archive_distribution" else "default")
        axes.set(xlim=model["x_domain"] if model["x_domain"][1] > model["x_domain"][0] else (model["x_domain"][0], model["x_domain"][0] + 1),
                 ylim=model["y_domain"], title=model["title"], xlabel=model["xlabel"], ylabel=model["ylabel"])
        axes.grid(alpha=0.25)
        if model["series"]:
            axes.legend(fontsize=8, loc="upper left", bbox_to_anchor=(0, -0.2), ncol=2)
        figure.subplots_adjust(left=0.1, right=0.98, top=0.9, bottom=0.33)
        figure.savefig(output / f'chart_{variant}_{model["id"]}.png')
        figure.clear()


CSS = """
*{box-sizing:border-box}body{margin:0;background:var(--background,#f3f6fb);color:var(--foreground,#17253a);font:14px/1.5 system-ui,sans-serif}main{max-width:1280px;margin:auto;padding:24px}h1{font-size:28px;margin:8px 0}h2{font-size:20px;margin:0 0 14px}h3{font-size:16px}p{margin:8px 0}a{color:var(--primary,#205ec5)}code{overflow-wrap:anywhere;font-size:12px}small{font-size:12px}nav{display:flex;flex-wrap:wrap;gap:10px;margin:14px 0}nav a{padding:6px 12px;border:1px solid var(--border,#d6dfea);border-radius:8px;text-decoration:none}.card,section{background:var(--card,#fff);border:1px solid var(--border,#d6dfea);border-radius:12px;padding:18px;margin:16px 0}.warning{border-left:5px solid #c16a12;background:var(--card,#fff7e9);padding:14px;margin:14px 0}.synthetic{background:#9f3425;color:white;font-weight:700;padding:12px;border-radius:8px}.grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:14px}.grid .card{margin:0}.big{font-size:26px;font-weight:700}.muted,.na{color:var(--muted-foreground,#617087)}.table-wrap{overflow:auto}table{border-collapse:collapse;width:100%;font-size:13px}th,td{padding:8px 10px;border-bottom:1px solid var(--border,#e0e7ef);text-align:right;vertical-align:top;min-width:100px}th:first-child{text-align:left;min-width:240px}thead th{background:var(--sidebar,#edf2f9)}tbody th{font-weight:500}td{position:relative}.value{position:relative;z-index:1}.bar{display:block;height:3px;background:#4678c0;min-width:0;margin-top:4px}.status{font-weight:700}details{border-top:1px solid var(--border,#d6dfea);padding:12px 0}summary{cursor:pointer;font-weight:600}li{margin:7px 0}.source{padding-bottom:10px;overflow-wrap:anywhere}@media(max-width:700px){main{padding:12px}.grid{grid-template-columns:1fr}h1{font-size:23px}}@media print{body{background:white}main{max-width:none;padding:0}nav{display:none}section{break-inside:avoid;border-radius:0}details{break-before:page}table{font-size:12px}.table-wrap{overflow:visible}}
"""


CSS += "\n.chart-panel svg{display:block;width:100%;height:auto;min-width:650px}.chart-panel{overflow:auto}.chart-panel h2{margin-bottom:6px}.chart-panel p{max-width:100ch}\n"


def render_dashboard(summary: dict[str, Any], variant: str) -> str:
    roles = ["so"] if variant == "B" else ["so", "ue"]
    include_archive = variant != "V"
    titles = {"A": "Все три контекста: SO, UE и архив", "B": "SO и архив маршрутизаторов", "V": "Парное сравнение SO / UE"}
    result = [f'<!doctype html><html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>{titles[variant]}</title><style>{CSS}</style></head><body><main>',
              f'<p class="muted">Traffic Core · отчёт {variant} · {summary["generated_at"]}</p><h1>{titles[variant]}</h1>']
    if summary["synthetic"]:
        result.append('<div class="synthetic">SYNTHETIC — синтетический проверочный пример. Не измерение полного графа и не свидетельство преимущества политики.</div>')
    result.append('<nav><a href="dashboard_A.html">А · все три</a><a href="dashboard_B.html">Б · SO + архив</a><a href="dashboard_V.html">В · SO / UE</a><a href="#pair">Сопоставимость</a><a href="#metrics">Показатели</a><a href="#archive">Архив</a><a href="#sources">Источники</a></nav>')
    result.append('<div class="warning">Политики стоимости не доказывают равновесие или оптимум. Архив — отдельный опыт поиска пути; отсутствующие показатели обозначены N/A. Старый baseline не запускался.</div>')
    if any(item["physical_invariants_passed"] is False for item in summary["diagnostics"].values()):
        result.append('<div class="synthetic">ВЫБОРОЧНЫЕ ПРОВЕРКИ ЗАНЯТОСТИ НЕ ПРОЙДЕНЫ. Отчёт только диагностический: результаты непригодны для доказательства эффективности политик; отношения UE/SO заблокированы. Эти проверки не охватывают все физические инварианты.</div>')
    pair = summary["pairing"]
    result.append(render_charts(summary, variant))
    result.append(f'<section id="pair"><h2>Сопоставимость SO / UE</h2><p class="status">{"Условия парности подтверждены по JSON" if pair["comparable"] else "Условия парности НЕ подтверждены; отношения отключены"}</p>')
    if pair["reasons"]:
        result.append("<ul>" + "".join(f"<li>{html.escape(reason)}</li>" for reason in pair["reasons"]) + "</ul>")
    result.append('<details><summary>Проверенные параметры обоих исходных прогонов</summary><div class="table-wrap"><table><thead><tr><th>Поле</th><th>SO</th><th>UE</th><th>Проверка</th></tr></thead><tbody>')
    for check in pair["checks"]:
        result.append(f'<tr><th>{check["field"]}</th><td>{display(check["so"])}</td><td>{display(check["ue"])}</td><td>{check["status"]}</td></tr>')
    result.append("</tbody></table></div></details></section>")
    result.append('<section><h2>Горизонт, цензура и фактический спрос</h2><div class="grid">')
    for role in roles:
        diagnostics = summary["diagnostics"][role]
        result.append(f'<div class="card"><h3>Oracle {role.upper()}</h3><p>Выборочные проверки занятости пройдены: <strong>{display(diagnostics["physical_invariants_passed"])}</strong>; глобальная ошибка занятости: {display(diagnostics["max_occupancy_conservation_error"])}; начальных рёбер сверх предела затора: {display(diagnostics["initial_over_jam_edges"])}</p><p>Выборочная сумма модулей ошибок по рёбрам: {display(diagnostics["max_edge_occupancy_conservation_error_l1"])}; агентов с недопустимым физическим ребром: {display(diagnostics["max_invalid_physical_edge_agents"])}</p><p class="muted">{html.escape(diagnostics["physical_checks_basis"])} Основание из JSON: {display(diagnostics["reported_physical_checks_basis"])}</p><p>Цензура временем: <strong>{display(diagnostics["time_censored"])}</strong>; незавершённых начатых поездок: {display(diagnostics["routes_unfinished"])}; неразрешённый спрос: {display(diagnostics["demand_unresolved"])}</p><p>Доля завершённых от запрошенных: {display(diagnostics["completion_share_of_requested"])}; запрошено / настроено агентов: {display(diagnostics["demand_share_of_configured_agents"])}</p><p>Переносов при заторе: {display(diagnostics["teleported_jam_count"])}; виртуальный буфер на конец: {display(diagnostics["virtual_buffer_agents_at_end"])}</p><p>Выборочный максимум буфера: {display(diagnostics["peak_virtual_buffer_agents_sampled"])} агентов; интеграл буфера: {display(diagnostics["virtual_buffer_agent_sec_sampled"])} агент·с. Выборочный максимум очереди: {display(diagnostics["peak_queue_agents_sampled"])} агентов; интеграл очереди: {display(diagnostics["queue_agent_sec_sampled"])} агент·с.</p></div>')
    result.append('</div><p class="muted">Число настроенных агентов не равно числу запрошенных поездок: выпуск может зависеть от суточного профиля. Нулевой конечный буфер не исключает его наличия ранее.</p></section>')
    if variant != "B":
        result.append('<div class="grid">')
        for ratio in summary["ratios"].values():
            reasons = "; ".join(ratio["reasons"])
            result.append(f'<div class="card"><h3>{html.escape(ratio["label"])}</h3><div class="big">{display(ratio["value"])}</div><p>Числитель UE / знаменатель SO · безразмерно</p><p class="muted">{html.escape(ratio["limitations"])}</p><p>{html.escape(reasons)}</p></div>')
        result.append("</div>")
    result.append('<div id="metrics"></div><details><summary>Полные конечные значения и единицы — дополнительные таблицы</summary>')
    for section in dict.fromkeys(row[4] for row in METRICS):
        result.append(f'<section><h2>{section}</h2>{metric_table(summary, roles, section, include_archive)}</section>')
    result.append('</details>')
    if include_archive:
        result.append(f'<section id="archive"><h2>Архив: все {summary["archive_row_count"]} записей из {summary["archive_file_count"]} файлов</h2><p>archival route benchmark · без отбора «лучшей» строки, без объединения опытов и без повторного запуска. Каждая таблица раскрывается отдельно.</p>{archive_tables(summary["archives"])}</section>')
    result.append('<section><h2>Границы интерпретации</h2><ul>' + "".join(f"<li>{html.escape(note)}</li>" for note in summary["limitations"]) + '</ul></section><section id="sources"><h2>Исходные JSON и происхождение данных</h2>')
    for role in roles:
        run = summary["runs"][role]
        provenance = run["provenance"]
        result.append(f'<div class="source"><h3>{run["label"]}</h3><p>{link(provenance["result"])} · SHA-256 <code>{provenance["result"]["sha256"]}</code></p>')
        if "manifest" in provenance:
            result.append(f'<p>Реестр запуска: {link(provenance["manifest"])} · SHA-256 <code>{provenance["manifest"]["sha256"]}</code></p>')
            result.append(f'<details><summary>Запись происхождения запуска</summary><pre>{html.escape(json.dumps(provenance["manifest_record"], ensure_ascii=False, indent=2))}</pre></details>')
        else:
            result.append('<p class="muted">Соседний manifest.json отсутствует; оборудование, команда и ревизия не подтверждены.</p>')
        result.append("</div>")
    if variant == "B":
        result.append(f'<p>UE использован только для проверки парности: {link(summary["runs"]["ue"]["provenance"]["result"])}</p>')
    result.append('<p><a href="summary.json">summary.json</a> · <a href="metrics.csv">metrics.csv</a> · значения CSV N/A соответствуют null в JSON.</p></section></main></body></html>')
    return "".join(result)


def write_outputs(summary: dict[str, Any], output: Path, png: bool = False) -> None:
    output.mkdir(parents=True, exist_ok=True)
    (output / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    metric_keys = list(dict.fromkeys([row[0] for row in METRICS] + [row[0] for row in ARCHIVE_METRICS.values()]))
    fields = ["kind", "label", "algorithm", "queue", "source_path", "source_sha256", "source_line_start", "source_line_end", *metric_keys]
    with (output / "metrics.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for row in [*summary["runs"].values(), *summary["archives"]]:
            source = row["source"] if "source" in row else row["provenance"]["result"]
            record = {"kind": row["kind"], "label": row["label"], "algorithm": row.get("algorithm", "N/A"),
                      "queue": row.get("queue", "N/A"), "source_path": source["path"], "source_sha256": source["sha256"],
                      "source_line_start": source.get("line_start", "N/A"), "source_line_end": source.get("line_end", "N/A")}
            record.update({key: "N/A" if row["metrics"].get(key) is None else row["metrics"][key] for key in metric_keys})
            writer.writerow(record)
    with (output / "time_series.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=["role", *TIME_FIELDS])
        writer.writeheader()
        for role, run in summary["runs"].items():
            for point in run["time_series"]["points"]:
                writer.writerow({"role": role, **{field: point.get(field) if point.get(field) is not None else "N/A" for field in TIME_FIELDS}})
    for variant in ("A", "B", "V"):
        models = chart_models(summary, variant)
        for model in models:
            (output / f'chart_{variant}_{model["id"]}.svg').write_text(svg_chart(model), encoding="utf-8")
        (output / f"dashboard_{variant}.html").write_text(render_dashboard(summary, variant), encoding="utf-8")
        if png:
            export_png(models, output, variant)


def load_repeatability_pairs(baseline_so: Path, baseline_ue: Path, manifest_path: Path) -> list[dict[str, Any]]:
    manifest_records = []
    for line_number, line in enumerate(manifest_path.read_text(encoding="utf-8").splitlines(), start=1):
        if not line.strip():
            continue
        record = json.loads(line)
        if record.get("status") != "completed" or record.get("exit_code") != 0:
            raise ValueError(f"{manifest_path}:{line_number}: повтор не завершён успешно")
        record["run_manifest_path"] = str(manifest_path.resolve())
        manifest_records.append(record)

    repeated = {role: [] for role in ("so", "ue")}
    for record in manifest_records:
        policy = record.get("policy")
        if policy not in repeated:
            continue
        path = Path(record.get("metrics_path", ""))
        if not path.is_file():
            raise ValueError(f"{manifest_path}: отсутствует метрика повтора {path}")
        raw = read_json(path)
        if raw.get("policy") not in (policy, f"oracle_{policy}"):
            raise ValueError(f"{path}: policy метрик не совпадает с manifest")
        if raw.get("seed") != record.get("effective_config", {}).get("seed"):
            raise ValueError(f"{path}: seed не совпадает с manifest")
        repeated[policy].append((record, path))

    baselines = {"so": baseline_so, "ue": baseline_ue}
    runs_by_role: dict[str, list[tuple[dict[str, Any] | None, Path]]] = {}
    for role, entries in repeated.items():
        entries.sort(key=lambda item: item[0].get("repeat") if type(item[0].get("repeat")) is int else -1)
        repeats = [item[0].get("repeat") for item in entries]
        if not entries or repeats != list(range(1, len(entries) + 1)):
            raise ValueError(f"{manifest_path}: повторы для {role} должны идти подряд от 1")
        paths = [path.resolve() for _record, path in entries]
        if len(paths) != len(set(paths)):
            raise ValueError(f"{manifest_path}: один metrics.json указан несколько раз для {role}")
        baseline = baselines[role].resolve()
        if baseline in paths:
            runs_by_role[role] = entries
        else:
            runs_by_role[role] = [(None, baselines[role]), *entries]

    if len(runs_by_role["so"]) != len(runs_by_role["ue"]):
        raise ValueError(f"{manifest_path}: число запусков SO и UE различается")
    if len(runs_by_role["so"]) < 2:
        raise ValueError(f"{manifest_path}: требуется не менее двух пар SO/UE")

    return [{"ordinal": ordinal, "so": runs_by_role["so"][ordinal - 1],
             "ue": runs_by_role["ue"][ordinal - 1]}
            for ordinal in range(1, len(runs_by_role["so"]) + 1)]


def summarize_repeatability(pairs: list[dict[str, Any]]) -> dict[str, Any]:
    sample_count = len(pairs)
    if sample_count < 2:
        raise ValueError("Для описательной повторяемости нужны не менее двух пар")
    metric_keys = ("demand_time_sec", "total_travel_time_sec", "completed_travel_time_sec",
                   "active_travel_time_sec", "external_wait_time_sec", "tti", "planned_vs_actual_ratio",
                   "routes_completed", "routes_unfinished", "demand_unresolved", "teleported_jam_count",
                   "routes_computed", "route_qps", "peak_waiting_admission_agents_sampled",
                   "peak_virtual_buffer_agents_sampled", "peak_queue_agents_sampled")
    static_keys = ("seed", "initial_demand_hash", "agents_configured", "asf", "duration_sec",
                   "actual_sim_time_sec", "dt_sec", "acceleration", "chaos_percent",
                   "data_path", "wp_dist", "build", "deadlock")
    runs = {role: [] for role in ("so", "ue")}
    mismatches = []
    for pair in pairs:
        for role in runs:
            manifest_record, path = pair[role]
            run = load_run(path, role)
            raw = run["raw"]
            if raw.get("interrupted") is not False:
                raise ValueError(f"{path}: прогон прерван или не содержит interrupted=false")
            if raw.get("actual_sim_time_sec") != raw.get("duration_sec") or not number(raw.get("duration_sec")) or raw["duration_sec"] <= 0:
                raise ValueError(f"{path}: ожидался полный объявленный положительный горизонт")
            if manifest_record is not None:
                snapshot = Path(manifest_record.get("source_snapshot_path", ""))
                provenance_source_config = source_info(snapshot) if snapshot.is_file() else None
                provenance_run_manifest = {"path": manifest_record.get("run_manifest_path"),
                    "run_id": manifest_record.get("run_id"), "git_revision": manifest_record.get("git_revision"),
                    "config_sha256": manifest_record.get("config_sha256"), "status": manifest_record.get("status"),
                    "exit_code": manifest_record.get("exit_code")}
            else:
                provenance_source_config = None
                provenance_run_manifest = None
            final_sample = raw.get("time_series", [{}])[-1] if raw.get("time_series") else {}
            unfinished, unresolved = run["metrics"].get("routes_unfinished"), run["metrics"].get("demand_unresolved")
            final_state = {field: final_sample.get(field) for field in
                ("physical_free_flow_agents", "physical_queue_agents", "physical_in_queue_agents",
                 "virtual_buffer_agents", "waiting_admission_agents", "pending_route_agents", "unfinished_trips", "unresolved_demand")}
            run["time_series"]["final_state"] = final_state
            run["time_series"]["final_physical_free_flow_agents"] = final_state["physical_free_flow_agents"]
            run["time_series"]["unresolved_equals_unfinished"] = (
                number(unfinished) and number(unresolved) and unfinished == unresolved)
            run["time_series"]["physical_equals_free_flow"] = (
                number(unfinished) and number(final_state["physical_free_flow_agents"]) and
                unfinished == final_state["physical_free_flow_agents"])
            physical_agents = (final_state["physical_free_flow_agents"] or 0) + (final_state["physical_queue_agents"] or 0)
            if number(unfinished) and number(final_state["virtual_buffer_agents"]):
                run["time_series"]["physical_equals_free_flow"] = (
                    unfinished == physical_agents + final_state["virtual_buffer_agents"])
            else:
                run["time_series"]["physical_equals_free_flow"] = (
                    number(unfinished) and unfinished == physical_agents)
            if not run["time_series"]["unresolved_equals_unfinished"]:
                mismatches.append(f"{role.upper()} пара {pair['ordinal']}: final unresolved != unfinished")
            if not run["time_series"]["physical_equals_free_flow"]:
                mismatches.append(f"{role.upper()} пара {pair['ordinal']}: unfinished не совпадает с суммой физических и VB-агентов")
            for field in ("physical_free_flow_agents", "physical_queue_agents", "virtual_buffer_agents", "waiting_admission_agents", "pending_route_agents", "unfinished_trips", "unresolved_demand"):
                if final_state[field] is not None and not number(final_state[field]):
                    mismatches.append(f"{role.upper()} пара {pair['ordinal']}: final {field} не является числом")
            if number(final_state["pending_route_agents"]) and number(unresolved) and final_state["pending_route_agents"] > unresolved:
                mismatches.append(f"{role.upper()} пара {pair['ordinal']}: pending_route_agents превышает unresolved demand")
            final_pending = final_state["pending_route_agents"]
            metric_pending = run["metrics"].get("pending_route_agents")
            if number(final_pending) and number(metric_pending) and final_pending != metric_pending:
                mismatches.append(f"{role.upper()} пара {pair['ordinal']}: конечный pending_route_agents не совпадает со сводной метрикой")
            if final_state["unfinished_trips"] != unfinished or final_state["unresolved_demand"] != unresolved:
                mismatches.append(f"{role.upper()} пара {pair['ordinal']}: конечные ряды не совпадают со сводными счётчиками")

            static_values = {key: get_value(raw, key) for key in static_keys}
            static_input_hash = hashlib.sha256(json.dumps(
                static_values, sort_keys=True, separators=(",", ":"), allow_nan=False
            ).encode("utf-8")).hexdigest()
            runs[role].append({"ordinal": pair["ordinal"], "run_id": manifest_record.get("run_id") if manifest_record else None,
                "static_input_hash": static_input_hash,
                "source": run["provenance"]["result"], "source_config": provenance_source_config,
                "run_manifest": provenance_run_manifest,
                "static": static_values,
                "metrics": {key: run["metrics"].get(key) for key in metric_keys},
                "time_series": {key: run["time_series"][key] for key in
                    ("status", "sample_count", "interval_min_sec", "interval_max_sec", "declared_interval_sec", "issues", "invariant_issues",
                     "final_physical_free_flow_agents", "unresolved_equals_unfinished", "physical_equals_free_flow", "final_state")}})
    for role in runs:
        baseline = runs[role][0]["static"]
        for run in runs[role][1:]:
            for field, value in run["static"].items():
                if not same_value(value, baseline[field]):
                    mismatches.append(f"{role.upper()} повтор {run['ordinal']}: {field} отличается от первого запуска")
    for ordinal in range(sample_count):
        so, ue = runs["so"][ordinal], runs["ue"][ordinal]
        for field in static_keys:
            if not same_value(so["static"][field], ue["static"][field]):
                mismatches.append(f"Пара {ordinal + 1}: SO/UE различаются по {field}")
        for role, run in (("SO", so), ("UE", ue)):
            if run["time_series"]["status"] != "available":
                mismatches.append(f"{role} пара {ordinal + 1}: временной ряд {run['time_series']['status']}")
            if run["time_series"]["invariant_issues"]:
                mismatches.append(f"{role} пара {ordinal + 1}: временной ряд содержит ненулевые проверки")
    statistics_by_role = {}
    paired = {}
    for key in metric_keys:
        statistics_by_role[key] = {}
        for role, observations in runs.items():
            values = [run["metrics"][key] for run in observations]
            valid = [value for value in values if number(value)]
            statistics_by_role[key][role] = {"values": values,
                "mean": statistics.fmean(valid) if len(valid) == sample_count else None,
                "sample_sd": statistics.stdev(valid) if len(valid) == sample_count else None,
                "min": min(valid) if len(valid) == sample_count else None,
                "max": max(valid) if len(valid) == sample_count else None}
        differences = []
        relative = []
        for ordinal in range(sample_count):
            so, ue = runs["so"][ordinal]["metrics"][key], runs["ue"][ordinal]["metrics"][key]
            delta = ue - so if number(ue) and number(so) else None
            differences.append(delta)
            relative.append((ue / so - 1) if number(ue) and number(so) and so != 0 else None)
        valid_differences = [value for value in differences if number(value)]
        paired[key] = {"values_ue_minus_so": differences, "relative_ue_vs_so": relative,
            "mean_descriptive": statistics.fmean(valid_differences) if len(valid_differences) == sample_count else None,
            "sample_sd_descriptive": statistics.stdev(valid_differences) if len(valid_differences) == sample_count else None,
            "min": min(valid_differences) if len(valid_differences) == sample_count else None,
            "max": max(valid_differences) if len(valid_differences) == sample_count else None,
            "pairing_basis": "Порядковое сопоставление по полному хешу набора статических входов; pathwise-идентичность асинхронных ответов не доказана."}
    return {"schema_version": 1, "kind": f"descriptive_repeatability_n{sample_count}", "sample_count": sample_count,
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "pairing_status": "static_inputs_match" if not mismatches else "not_comparable", "pairing_issues": mismatches,
        "interpretation": f"Описательные статистики {sample_count} парных наблюдений на политику. Без теста значимости, доверительных интервалов, PoA или вывода о равновесии. Парные UE−SO — порядковые разности, не pathwise сравнение. Временные ряды повторов хранятся только как отдельные исходные запуски и здесь не усредняются.",
        "runs": runs, "statistics": statistics_by_role, "paired_differences": paired,
        "repeat_manifest": next((pair["so"][0].get("run_manifest_path") for pair in pairs if pair["so"][0]), None)}


def render_repeatability_svg(summary: dict[str, Any], metric: str) -> str:
    stats = summary["statistics"][metric]
    values = [value for role in ("so", "ue") for value in stats[role]["values"] if number(value)]
    if not values:
        return '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 900 400"><text x="30" y="40">Нет наблюдений</text></svg>'
    low, high = min(values), max(values)
    padding = (high - low) * 0.15 or max(abs(high) * 0.05, 1.0)
    low, high = low - padding, high + padding
    def py(value: float) -> float:
        return 330 - (value - low) / (high - low) * 260
    positions = list(range(1, summary["sample_count"] + 1))
    left, right = 150.0, 840.0
    step = (right - left) / max(1, len(positions) - 1)
    colors = {"so": "#1767a4", "ue": "#d26018"}
    result = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 900 400" role="img" aria-label="{summary["sample_count"]} отдельных значений SO и UE: {html.escape(metric)}">',
        '<rect width="900" height="400" fill="white"/><g font-family="system-ui,sans-serif" font-size="14" fill="#17253a">']
    for tick in range(5):
        value = low + (high - low) * tick / 4
        y = py(value)
        result.append(f'<path d="M 110 {y:.2f} H 840" stroke="#d6dfea"/><text x="100" y="{y + 4:.2f}" text-anchor="end">{display(value)}</text>')
    for pair_index, ordinal in enumerate(positions):
        x = left + pair_index * step
        result.append(f'<path d="M {x} 70 V 330" stroke="#edf0f4"/><text x="{x}" y="360" text-anchor="middle">Пара {ordinal}</text>')
        for offset, role in ((-7, "so"), (7, "ue")):
            value = stats[role]["values"][pair_index]
            if number(value):
                result.append(f'<circle cx="{x + offset}" cy="{py(value):.2f}" r="6" fill="{colors[role]}"><title>{role.upper()} · пара {ordinal}: {display(value)}</title></circle>')
    result.append('<circle cx="200" cy="30" r="6" fill="#1767a4"/><text x="214" y="35">SO</text><circle cx="280" cy="30" r="6" fill="#d26018"/><text x="294" y="35">UE</text></g></svg>')
    return "".join(result)


def write_repeatability_outputs(summary: dict[str, Any], output: Path) -> None:
    output.mkdir(parents=True, exist_ok=True)
    (output / "repeatability_summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    run_manifest_path = None
    with (output / "repeatability_runs.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=["ordinal_pair", "role", "run_id", "metrics_json", "sha256", "sample_count", "final_unfinished_trips", "final_unresolved_demand", "final_physical_free_flow_agents", "final_physical_queue_agents", "final_physical_in_queue_agents", "final_virtual_buffer_agents", "final_waiting_admission_agents", "final_pending_route_agents"])
        writer.writeheader()
        for role, observations in summary["runs"].items():
            for run in observations:
                state = run["time_series"]["final_state"]
                writer.writerow({"ordinal_pair": run["ordinal"], "role": role, "run_id": run["run_id"] or "baseline", "metrics_json": run["source"]["path"], "sha256": run["source"]["sha256"], "sample_count": run["time_series"]["sample_count"], **{f"final_{field}": state[field] if state[field] is not None else "N/A" for field in ("unfinished_trips", "unresolved_demand", "physical_free_flow_agents", "physical_queue_agents", "physical_in_queue_agents", "virtual_buffer_agents", "waiting_admission_agents", "pending_route_agents")}})
    metric_names = {"demand_time_sec": ("Время всего спроса", "агент·с"),
        "total_travel_time_sec": ("Время начатых поездок", "агент·с"), "tti": ("TTI к исходному маршруту", "отношение"),
        "planned_vs_actual_ratio": ("Фактическое / начальное плановое время", "отношение"),
        "teleported_jam_count": ("Переносы при заторе", "событий"),
        "routes_computed": ("Вычисленные маршруты", "маршрутов"),
        "routes_completed": ("Завершённые поездки", "поездок"),
        "demand_unresolved": ("Неразрешённый спрос", "поездок")}
    with (output / "repeatability.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream)
        sample_count = summary["sample_count"]
        writer.writerow(["metric", "label", "unit", *[f"so{index}" for index in range(1, sample_count + 1)],
                         "so_mean", "so_sample_sd", *[f"ue{index}" for index in range(1, sample_count + 1)],
                         "ue_mean", "ue_sample_sd", *[f"ue_minus_so_{index}" for index in range(1, sample_count + 1)]])
        for key, (label, unit) in metric_names.items():
            row = [key, label, unit]
            for role in ("so", "ue"):
                stats = summary["statistics"][key][role]
                row.extend(value if value is not None else "N/A" for value in stats["values"])
                row.extend(stats[name] if stats[name] is not None else "N/A" for name in ("mean", "sample_sd"))
            row.extend(value if value is not None else "N/A" for value in summary["paired_differences"][key]["values_ue_minus_so"])
            writer.writerow(row)
    parts = ['<!doctype html><html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Повторяемость Казань, n=3</title><style>body{font:15px/1.5 system-ui,sans-serif;max-width:1200px;margin:auto;padding:24px;background:#f3f6fb;color:#17253a}section{background:white;padding:18px;margin:16px 0;border:1px solid #d6dfea}svg{width:100%;height:auto;max-width:900px}table{border-collapse:collapse;width:100%;overflow:auto}th,td{padding:8px;border-bottom:1px solid #d6dfea;text-align:right}th:first-child{text-align:left}.warn{border-left:5px solid #c16a12;padding:12px;background:#fff7e9}code{overflow-wrap:anywhere}</style></head><body><h1>Повторяемость часовых прогонов в Казани</h1>']
    parts[0] = parts[0].replace("n=3", f"n={sample_count}")
    parts.append(f'<p>Статус проверок входов: <strong>{html.escape(summary["pairing_status"])}</strong>. По {sample_count} отдельных наблюдений на SO и UE.</p>')
    parts.append(f'<p class="warn">{html.escape(summary["interpretation"])}</p>')
    if summary["pairing_issues"]:
        parts.append('<section class="warn"><h2>Проблемы сопоставимости</h2><ul>' + "".join(f"<li>{html.escape(issue)}</li>" for issue in summary["pairing_issues"]) + '</ul></section>')
    pair_labels = ",".join(str(index) for index in range(1, sample_count + 1))
    parts.append(f'<section><h2>Описательные показатели и парные разности</h2><p>UE−SO вычислено по порядковым парам {pair_labels} при одинаковых seed и хеше начального спроса. Это не pathwise сравнение: порядок асинхронных ответов не доказан.</p><div style="overflow:auto"><table><thead><tr><th>Метрика</th><th>Ед.</th><th>SO {pair_labels}</th><th>Среднее ± SD</th><th>UE {pair_labels}</th><th>Среднее ± SD</th><th>UE−SO, {pair_labels}</th><th>Размах Δ</th></tr></thead><tbody>')
    for key, (label, unit) in metric_names.items():
        so, ue, delta = (summary["statistics"][key][role] for role in ("so", "ue")), summary["statistics"][key]["ue"], summary["paired_differences"][key]
        so_stats = summary["statistics"][key]["so"]
        fmt = lambda values: ", ".join(display(value) for value in values)
        parts.append(f'<tr><th>{html.escape(label)}</th><td>{unit}</td><td>{fmt(so_stats["values"])}</td><td>{display(so_stats["mean"])} ± {display(so_stats["sample_sd"])}</td><td>{fmt(ue["values"])}</td><td>{display(ue["mean"])} ± {display(ue["sample_sd"])}</td><td>{fmt(delta["values_ue_minus_so"])}</td><td>{display(delta["min"])}…{display(delta["max"])}</td></tr>')
    parts.append('</tbody></table></div></section>')
    for key, (label, unit) in metric_names.items():
        parts.append(f'<section><h2>{html.escape(label)} · {unit}</h2>{render_repeatability_svg(summary, key)}<p>Точки — отдельные запуски, объединённые только визуально по порядковому номеру. Временные ряды между повторами не усреднялись.</p></section>')
    parts.append('<section><h2>Проверенные источники и временные ряды</h2>')
    for role, observations in summary["runs"].items():
        parts.append(f'<h3>{role.upper()}</h3><ul>')
        for run in observations:
            state = run["time_series"]["final_state"]
            manifest = run.get("run_manifest")
            manifest_text = f' · run_id {html.escape(str(manifest["run_id"]))}' if manifest else ""
            config = run.get("source_config")
            config_link = f'<a href="{html.escape(config["uri"], quote=True)}">source-suite.toml</a>' if config else "исходный TOML недоступен"
            parts.append(f'<li>Пара {run["ordinal"]}: <a href="{html.escape(run["source"]["uri"], quote=True)}">metrics.json</a>, SHA-256 <code>{run["source"]["sha256"]}</code>; {config_link}{manifest_text}; ряд {run["time_series"]["sample_count"]} образцов, {display(run["time_series"]["interval_min_sec"])}…{display(run["time_series"]["interval_max_sec"])} с. Финально: начато, не завершено {display(state["unfinished_trips"])} (= unresolved {display(state["unresolved_demand"])}); physical FREE_FLOW {display(state["physical_free_flow_agents"])}; ACTIVE_QUEUE {display(state["physical_queue_agents"])}, VB {display(state["virtual_buffer_agents"])}, admission {display(state["waiting_admission_agents"])}, pending {display(state["pending_route_agents"])}. Ряд не усреднялся.</li>')
        parts.append('</ul>')
    if summary.get("audit_report"):
        source = summary["audit_report"]
        parts.append(f'<p>Отдельный аудит незавершённых поездок: <a href="{html.escape(source["uri"], quote=True)}">{html.escape(Path(source["path"]).name)}</a>.</p>')
    parts.append(f'<p>JSONL-реестр исходных повторов: <code>{html.escape(str(run_manifest_path or "N/A"))}</code>. {html.escape(summary["interpretation"])}</p>')
    parts.append('<p>Исходные временные кривые каждой пары доступны отдельно в <a href="dashboard_A.html">панелях A/B/V</a> и <a href="time_series.csv">CSV исходной пары</a>. Архивные маршрутизаторы являются отдельными измерениями поиска пути и не объединяются с повторяемостью симуляции. Полные числа доступны в <a href="repeatability.csv">repeatability.csv</a>, <a href="repeatability_runs.csv">repeatability_runs.csv</a> и <a href="repeatability_summary.json">repeatability_summary.json</a>.</p></section></body></html>')
    (output / "repeatability.html").write_text("".join(parts), encoding="utf-8")
    for key in metric_names:
        model = render_repeatability_svg(summary, key)
        (output / f"repeatability_{key}.svg").write_text(model, encoding="utf-8")
        try:
            from matplotlib.backends.backend_agg import FigureCanvasAgg
            from matplotlib.figure import Figure
        except ImportError:
            continue
        print(f"[repeatability PNG {key}]", flush=True)
        values_by_role = {role: summary["statistics"][key][role]["values"] for role in ("so", "ue")}
        figure = Figure(figsize=(9, 4), dpi=150)
        FigureCanvasAgg(figure)
        axes = figure.subplots()
        positions = list(range(1, sample_count + 1))
        for role, color, offset in (("so", "#1767a4", -0.08), ("ue", "#d26018", 0.08)):
            values = values_by_role[role]
            axes.scatter([position + offset for position in positions if number(values[position - 1])],
                [values[position - 1] for position in positions if number(values[position - 1])],
                label=role.upper(), color=color, zorder=3)
        axes.set_xticks(positions, [f"Пара {position}" for position in positions])
        axes.set_title(metric_names[key][0])
        axes.set_ylabel(metric_names[key][1])
        axes.grid(axis="y", alpha=0.25)
        axes.legend()
        figure.savefig(output / f"repeatability_{key}.png")
        figure.clear()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--so", type=Path, required=True, help="JSON прогона Oracle SO")
    parser.add_argument("--ue", type=Path, required=True, help="JSON прогона Oracle UE")
    parser.add_argument("--archives-dir", type=Path, default=Path(__file__).resolve().parents[1] / "stats")
    parser.add_argument("--output", type=Path, required=True, help="Каталог CSV, JSON и HTML")
    parser.add_argument("--repeat-manifest", type=Path, help="JSONL двух повторов SO/UE для отдельной сводки повторяемости n=3")
    parser.add_argument("--audit-report", type=Path, help="Дополнительный отчёт аудита незавершённых поездок для ссылки из сводки повторов")
    parser.add_argument("--png", action="store_true", help="Дополнительно сохранить PNG, только если matplotlib уже установлен")
    parser.add_argument("--synthetic", action="store_true", help="Явно пометить проверочный синтетический пример")
    args = parser.parse_args(argv)
    print("[1/3] Чтение исходных SO/UE JSON и архивов, без запуска baseline", flush=True)
    so, ue = load_run(args.so, "so"), load_run(args.ue, "ue")
    archives = load_archives(args.archives_dir)
    print(f"[2/3] Проверка парности; архивных строк: {len(archives)}", flush=True)
    summary = compare_runs(so, ue, archives, args.synthetic)
    write_outputs(summary, args.output, png=args.png)
    if args.repeat_manifest:
        pairs = load_repeatability_pairs(args.so, args.ue, args.repeat_manifest)
        repeatability = summarize_repeatability(pairs)
        if args.audit_report:
            repeatability["audit_report"] = {"path": str(args.audit_report.resolve()), "uri": args.audit_report.resolve().as_uri()}
        write_repeatability_outputs(repeatability, args.output)
    print(f"[3/3] Готово: {args.output}; парность={'да' if summary['pairing']['comparable'] else 'нет'}", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as error:
        print(f"Ошибка анализа: {error}", file=sys.stderr)
        raise SystemExit(2)
