if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "The B module requires Linux (native or WSL2).")
endif()

find_package(OpenCV 4 REQUIRED COMPONENTS core imgproc imgcodecs)
add_library(pv_worker STATIC image.cpp protocol.cpp pool.cpp)
target_compile_features(pv_worker PUBLIC cxx_std_17)
target_compile_definitions(pv_worker PRIVATE _GNU_SOURCE)
target_include_directories(pv_worker PUBLIC
  "${CMAKE_CURRENT_LIST_DIR}/../../include" ${OpenCV_INCLUDE_DIRS})
target_link_libraries(pv_worker PUBLIC ${OpenCV_LIBS})
target_compile_options(pv_worker PRIVATE -Wall -Wextra -Wpedantic)

add_executable(pv_worker_process worker_main.cpp)
target_link_libraries(pv_worker_process PRIVATE pv_worker)
add_executable(pv_worker_demo demo.cpp)
target_link_libraries(pv_worker_demo PRIVATE pv_worker)

if(BUILD_TESTING)
  add_executable(pv_worker_tests ../../tests/worker_tests.cpp)
  target_link_libraries(pv_worker_tests PRIVATE pv_worker)
  add_test(NAME worker_integration COMMAND pv_worker_tests $<TARGET_FILE:pv_worker_process>)
  set_tests_properties(worker_integration PROPERTIES TIMEOUT 40)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME offline_image_backup COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../../tests/test_disk_backup.py")
  add_test(NAME worker_experiment_smoke COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../../scripts/benchmark_worker.py"
    $<TARGET_FILE:pv_worker_demo> --smoke)
  set_tests_properties(worker_experiment_smoke PROPERTIES TIMEOUT 20)
endif()
