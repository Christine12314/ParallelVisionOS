find_package(nlohmann_json REQUIRED)

add_library(pv_recovery_store recovery_store.cpp)
target_link_libraries(pv_recovery_store
  PUBLIC pv_storage
  PRIVATE nlohmann_json::nlohmann_json
)
target_compile_options(pv_recovery_store PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  add_executable(pv_recovery_store_tests ../../tests/recovery_store_tests.cpp)
  target_link_libraries(pv_recovery_store_tests
    PRIVATE pv_recovery_store pv_scheduler nlohmann_json::nlohmann_json
  )
  target_compile_options(pv_recovery_store_tests PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME d_restart_recovery COMMAND pv_recovery_store_tests)
  set_tests_properties(d_restart_recovery PROPERTIES TIMEOUT 30)

  if(TARGET pv_server AND TARGET pv_worker_process AND TARGET pv_worker_demo
     AND TARGET mkfs)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME d_server_fault_injection
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/scripts/d_server_fault_injection.py"
        --server $<TARGET_FILE:pv_server>
        --worker $<TARGET_FILE:pv_worker_process>
        --demo $<TARGET_FILE:pv_worker_demo>
        --mkfs $<TARGET_FILE:mkfs>
        --seed 20261210
        --repeats 1
        --worker-delay-ms 1100
        --scenarios worker_executing partial_commit
        --output-csv "${CMAKE_BINARY_DIR}/d-server-fault-injection.csv"
    )
    set_tests_properties(d_server_fault_injection PROPERTIES TIMEOUT 180)
  endif()
endif()
