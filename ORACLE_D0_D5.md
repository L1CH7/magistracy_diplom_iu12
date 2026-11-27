# Изолированный exact-oracle D0–D7

## Модель и пределы вывода

Это малый исследовательский стенд в `/var/tmp/scratch/so-coder-RD3-20261127`, не production-код и не проверка Казани. Он моделирует конечные дискретно-событийные состояния с FIFO-порядком на ребре, временем физического прохождения, capacity на ребре и проверкой capacity в момент фактического перехода. Атомарной резервации полного маршрута нет.

Каждый `Case` содержит независимую явную ориентированную смежность `transitions`; она не выводится из candidate routes. Все ребра и дуги каждого маршрута валидируются до построения состояния. Запрещенная дуга выдаёт отдельный `InvalidTopology` с кодом `invalid_topology`; это проверяется через `solve_case`, `simulate_fixed` и `replay_witness`. Начальный roster может превышать capacity: лишние заявки остаются ожидающими в FIFO; физическая capacity ограничивает только активных и статических держателей.

Базовая μ сохраняет strict FIFO: только голова очереди может выполнить admission/move. Исключение `free_flow=True` существует только внутри D5a как диагностический контрпример для альтернативной positional/non-head дисциплины. Поэтому D5a намеренно нарушает strict FIFO и не является утверждением о production-механике; его назначение — проверить чувствительность front-only detector к non-head движению. D5b возвращается к диагностике полностью заблокированных holders.

Стенд намеренно поддерживает только `request == 0` (все D0–D7 заявки возникают при `t=0`). Любая ненулевая заявка немедленно отклоняется исключением `UnsupportedDueSemantics` с кодом `unsupported_due_semantics`; расписание будущего admission пока не моделируется.

Для каждого плана перебираются legal event orderings и выбирается минимум `J = Σ(arrival_i − request_i)`. При `allow_voluntary_wait=True` разрешено ждать только до ближайшей строго будущей готовности; произвольные временные шаги не добавляются. `unresolved` означает, что исчерпывающий перебор не нашёл legal continuation; `bounded` означает отсечение пределом, не доказательство отсутствия решения.

## Контрольные случаи

- D0: замкнутый 3-cycle без выхода → `unresolved`.
- D1: физический свободный hold/выход → `terminal`, J=6.
- D2: hold занят внешним держателем → `unresolved`.
- D3: два параллельных ребра → J*=2.
- D4: четыре safe candidate plan → J*=3.
- D5a/D5b: multi-capacity detector sensitivity и all-blocked holders; exact результаты J=12 и `unresolved` соответственно.
- D6: forced-immediate режим для `A,S,X` не разрешает добровольное ожидание и возвращает `unresolved`.
- D7: тот же граф с ожиданием до t=2 даёт terminal witness: `b:X→S` в t=2, `a:A→S` в t=3, `a:S→X` в t=4, выход в t=6; J=9. В witness явно присутствует `wait`, а replay проверяет каждый переход и сохранение arrival-cost.
- InvalidTopology: A и B существуют, но явная смежность не содержит A→B; все три API отвергают кандидат.

> [!WARNING]
> Это микрооракул, а не доказательство безопасности production CAP. Не переносить его verdict на Казань, CAP, virtual layer или другие правила допуска без отдельной леммы.

## Запуск

```bash
python3 -m py_compile /var/tmp/scratch/so-coder-RD3-20261127/oracle_d0_d4.py /var/tmp/scratch/so-coder-RD3-20261127/test_oracle_d0_d5.py /var/tmp/scratch/so-coder-RD3-20261127/test_unsupported_due_semantics.py
python3 /var/tmp/scratch/so-coder-RD3-20261127/test_oracle_d0_d5.py
python3 /var/tmp/scratch/so-coder-RD3-20261127/test_unsupported_due_semantics.py
```

Запуск обычного CPython однопоточный; CMake, production CAP, Казань и тяжёлые серии не нужны.
