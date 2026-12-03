add_library(pv_scheduler STATIC
    ../scheduler/scheduler.cpp
    dispatch_loop.cpp
    sessions.cpp
    ../recovery/recovery_controller.cpp
)
target_link_libraries(pv_scheduler PUBLIC pv_worker)
target_compile_options(pv_scheduler PRIVATE -Wall -Wextra -Wpedantic)

add_executable(pv_schedule_benchmark benchmark.cpp)
target_link_libraries(pv_schedule_benchmark PRIVATE pv_scheduler)

if(BUILD_TESTING)
  add_executable(pv_scheduler_tests ../../tests/scheduler_tests.cpp)
  target_link_libraries(pv_scheduler_tests PRIVATE pv_scheduler)
  add_test(NAME a_scheduler COMMAND pv_scheduler_tests $<TARGET_FILE:pv_worker_process>)
  set_tests_properties(a_scheduler PROPERTIES TIMEOUT 20)
  add_executable(pv_recovery_tests ../../tests/recovery_controller_tests.cpp)
  target_link_libraries(pv_recovery_tests PRIVATE pv_scheduler)
  target_compile_options(pv_recovery_tests PRIVATE -Wall -Wextra -Wpedantic)

  add_test(
      NAME d_recovery
      COMMAND pv_recovery_tests $<TARGET_FILE:pv_worker_process>
  )

  set_tests_properties(d_recovery PROPERTIES TIMEOUT 20)
endif()

option(PV_BUILD_HTTP_AUTH "Build the A HTTP server" OFF)
if(PV_BUILD_HTTP_AUTH)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib)
  find_package(nlohmann_json REQUIRED)
  add_library(pv_http_auth STATIC http_auth.cpp http_jobs.cpp)
  target_link_libraries(pv_http_auth PUBLIC pv_scheduler PkgConfig::HTTPLIB PRIVATE nlohmann_json::nlohmann_json)
  target_compile_options(pv_http_auth PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(pv_server server_main.cpp)
  target_link_libraries(pv_server PRIVATE pv_http_auth nlohmann_json::nlohmann_json)
  target_compile_options(pv_server PRIVATE -Wall -Wextra -Wpedantic)
  if(BUILD_TESTING)
    add_executable(pv_http_auth_tests ../../tests/http_auth_tests.cpp)
    target_link_libraries(pv_http_auth_tests PRIVATE pv_http_auth nlohmann_json::nlohmann_json)
    add_test(NAME a_http_auth COMMAND pv_http_auth_tests)
    set_tests_properties(a_http_auth PROPERTIES TIMEOUT 10)
  endif()
endif()
