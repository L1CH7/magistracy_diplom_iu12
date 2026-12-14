# Проверка реального движка без копирования генератора двоичных данных.
# Все журналы и искусственные наборы сохраняются вне репозитория.
if(NOT DEFINED FIXTURE_GENERATOR OR NOT EXISTS "${FIXTURE_GENERATOR}" OR
   NOT DEFINED ENGINE_TEST OR NOT EXISTS "${ENGINE_TEST}")
    message(FATAL_ERROR "Нужны существующие FIXTURE_GENERATOR и ENGINE_TEST")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef run_id)
set(root "/var/tmp/scratch/traffic-core-engine-admission-${run_id}")
if(EXISTS "${root}")
    message(FATAL_ERROR "Каталог уже существует, перезапись запрещена: ${root}")
endif()
file(MAKE_DIRECTORY "${root}")
message(STATUS "Искусственные наборы и журналы: ${root}")

set(scenario "# Искусственный спрос интеграционного теста, не модель города.\ncommuters: 0.0\ncommercial: 0.0\npublic_transport: 0.0\nrandom: 1.0\ntime_to_teleport_sec: 130.0\nmin_virtual_speed_mps: 1.3\nmeso_jam_threshold_pct: 0.70\nprofile:\n  - hour: 0.0, ratio: 1.0\ncenter:\n  lat: 1.0\n  lon: 1.0\n  radius_km: 1.0\nresidential:\n")

foreach(mode IN ITEMS oracle fallback)
    set(case_root "${root}/${mode}")
    set(data "${case_root}/data")
    execute_process(
        COMMAND "${FIXTURE_GENERATOR}" --write-fixture "${data}"
        RESULT_VARIABLE prepared
        OUTPUT_FILE "${root}/${mode}-prepare.stdout.log"
        ERROR_FILE "${root}/${mode}-prepare.stderr.log"
        TIMEOUT 30)
    if(NOT "${prepared}" STREQUAL "0")
        message(FATAL_ERROR "Ошибка генерации ${mode}: ${prepared}; журналы: ${root}")
    endif()
    file(MAKE_DIRECTORY "${case_root}/configs/simulation")
    file(WRITE "${case_root}/configs/simulation/scenario.yaml" "${scenario}")

    if(mode STREQUAL "oracle")
        set(expect_oracle 1)
        set(agents 5000)
        set(duration 7200)
    else()
        # Удаляются ровно два файла только что созданного искусственного набора.
        if(NOT EXISTS "${data}/SYNTHETIC_FIXTURE.txt" OR
           NOT EXISTS "${data}/zone_labels.bin" OR NOT EXISTS "${data}/hub_nodes.bin")
            message(FATAL_ERROR "Неполный искусственный набор: ${data}")
        endif()
        file(REMOVE "${data}/zone_labels.bin" "${data}/hub_nodes.bin")
        set(expect_oracle 0)
        set(agents 32)
        set(duration 600)
    endif()

    message(STATUS "Проверка ${mode}: agents=${agents}, duration=${duration}")
    execute_process(
        COMMAND "${ENGINE_TEST}" --data "${data}" --expect-oracle "${expect_oracle}"
                --agents "${agents}" --duration "${duration}"
        RESULT_VARIABLE tested
        OUTPUT_FILE "${root}/${mode}.stdout.log"
        ERROR_FILE "${root}/${mode}.stderr.log"
        TIMEOUT 120)
    if(NOT "${tested}" STREQUAL "0")
        message(FATAL_ERROR "Проверка ${mode} завершилась с ${tested}; журналы: ${root}")
    endif()
    message(STATUS "${mode}: успешно; журнал ${root}/${mode}.stdout.log")
endforeach()
message(STATUS "Oracle и TD-ALT прошли проверку; артефакты сохранены: ${root}")
