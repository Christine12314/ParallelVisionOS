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
endif()
