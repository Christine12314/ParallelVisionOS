# Add after A's worker/server targets when merging into A's repository.
if(NOT PV_AB_SOURCE_DIR)
  set(PV_AB_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
endif()
find_package(nlohmann_json REQUIRED)
add_library(pv_storage ../src/fs/job_storage.cpp)
target_include_directories(pv_storage PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../src/fs")
target_link_libraries(pv_storage PUBLIC oslab_fs pv_worker PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(pv_storage PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
if(BUILD_TESTING)
  add_executable(pv_storage_tests ../tests/ab_storage_tests.cpp)
  target_link_libraries(pv_storage_tests PRIVATE pv_storage pv_scheduler nlohmann_json::nlohmann_json)
  add_test(NAME abc_storage_integration COMMAND pv_storage_tests $<TARGET_FILE:pv_worker_process>)
  set_tests_properties(abc_storage_integration PROPERTIES TIMEOUT 90)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME bc_real_disk_backup COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tests/test_real_backup.py"
    $<TARGET_FILE:pv_storage_tests> $<TARGET_FILE:fsctl>
    "${PV_AB_SOURCE_DIR}/scripts/disk_backup.py")
  set_tests_properties(bc_real_disk_backup PROPERTIES TIMEOUT 60)
endif()
