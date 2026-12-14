if(NOT DEFINED FIXTURE_GENERATOR OR NOT EXISTS "${FIXTURE_GENERATOR}" OR
   NOT DEFINED ROUTER_TEST OR NOT EXISTS "${ROUTER_TEST}")
    message(FATAL_ERROR "Нужны существующие FIXTURE_GENERATOR и ROUTER_TEST")
endif()

string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef run_id)
set(root "/var/tmp/scratch/traffic-core-router-forecast-${run_id}")
if(EXISTS "${root}")
    message(FATAL_ERROR "Каталог уже существует, перезапись запрещена: ${root}")
endif()
set(data "${root}/data")
file(MAKE_DIRECTORY "${root}")
execute_process(
    COMMAND "${FIXTURE_GENERATOR}" --write-fixture "${data}"
    RESULT_VARIABLE prepared
    OUTPUT_FILE "${root}/prepare.stdout.log"
    ERROR_FILE "${root}/prepare.stderr.log"
    TIMEOUT 30)
if(NOT "${prepared}" STREQUAL "0")
    message(FATAL_ERROR "Ошибка генерации fixture: ${prepared}; журналы: ${root}")
endif()

execute_process(
    COMMAND "${ROUTER_TEST}" --data "${data}"
    RESULT_VARIABLE tested
    OUTPUT_FILE "${root}/router.stdout.log"
    ERROR_FILE "${root}/router.stderr.log"
    TIMEOUT 120)
if(NOT "${tested}" STREQUAL "0")
    message(FATAL_ERROR "RouterManager integration test завершился с ${tested}; журналы: ${root}")
endif()
message(STATUS "RouterManager forecast integration passed; журналы: ${root}")
