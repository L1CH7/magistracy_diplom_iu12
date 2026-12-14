if(NOT DEFINED FIXTURE_GENERATOR OR NOT EXISTS "${FIXTURE_GENERATOR}" OR
   NOT DEFINED ENGINE_TEST OR NOT EXISTS "${ENGINE_TEST}")
    message(FATAL_ERROR "Нужны существующие FIXTURE_GENERATOR и ENGINE_TEST")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef run_id)
set(root "/var/tmp/scratch/traffic-core-temporal-od-${run_id}")
if(EXISTS "${root}")
    message(FATAL_ERROR "Каталог уже существует, перезапись запрещена: ${root}")
endif()
file(MAKE_DIRECTORY "${root}")
message(STATUS "Искусственные данные и журналы: ${root}")

set(case_root "${root}/controlled-prewarm")
set(data "${case_root}/data")
execute_process(
    COMMAND "${FIXTURE_GENERATOR}" --write-fixture "${data}"
    RESULT_VARIABLE prepared
    OUTPUT_FILE "${root}/prepare.stdout.log"
    ERROR_FILE "${root}/prepare.stderr.log"
    TIMEOUT 30)
if(NOT "${prepared}" STREQUAL "0")
    message(FATAL_ERROR "Ошибка создания искусственной фикстуры: ${prepared}; журналы: ${root}")
endif()

file(MAKE_DIRECTORY "${case_root}/configs/simulation")
file(WRITE "${case_root}/configs/simulation/scenario.yaml"
"commuters: 0.0\ncommercial: 1.0\npublic_transport: 0.0\nrandom: 0.0\ntime_to_teleport_sec: 130.0\nmin_virtual_speed_mps: 1.3\nmeso_jam_threshold_pct: 0.70\nprofile:\n  - hour: 0.0, ratio: 1.0\ncenter:\n  lat: 1.002\n  lon: 1.0\n  radius_km: 0.05\nresidential:\n  - name: \"origin\", lat: 1.003, lon: 1.0, radius_km: 0.05, weight: 1.0\n")

execute_process(
    COMMAND "${ENGINE_TEST}" --data "${data}"
    RESULT_VARIABLE tested
    OUTPUT_FILE "${root}/temporal-od.stdout.log"
    ERROR_FILE "${root}/temporal-od.stderr.log"
    TIMEOUT 60)
if(NOT "${tested}" STREQUAL "0")
    message(FATAL_ERROR "Temporal OD test завершился с ${tested}; журналы: ${root}")
endif()
message(STATUS "Temporal OD test прошёл; журнал: ${root}/temporal-od.stdout.log")
