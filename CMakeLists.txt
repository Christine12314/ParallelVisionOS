cmake_minimum_required(VERSION 3.16)
project(ParallelVisionOS LANGUAGES CXX)
include(CTest)
add_subdirectory(src/worker)
add_subdirectory(src/server)
add_subdirectory(src/fs)
add_subdirectory(integration)
add_subdirectory(src/recovery)
if(TARGET pv_server)
  target_link_libraries(pv_server PRIVATE pv_storage pv_recovery_store)
  if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME week1_http_e2e COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/week1_http_e2e.py
      $<TARGET_FILE:pv_server> $<TARGET_FILE:pv_worker_process>
      $<TARGET_FILE:pv_worker_demo> $<TARGET_FILE:mkfs> $<TARGET_FILE:fsctl>)
    set_tests_properties(week1_http_e2e PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} TIMEOUT 90)
  endif()
endif()
