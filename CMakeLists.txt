cmake_minimum_required(VERSION 3.16)
project(mARScomNetwork LANGUAGES CXX)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)
add_library(network STATIC
  src/frame.cpp src/json.cpp src/sha256.cpp src/frequency_text.cpp
  src/net.cpp src/run_program.cpp src/services.cpp src/channels.cpp
  src/route.cpp src/store.cpp src/parts.cpp src/link_monitor.cpp
  src/loopback_modem.cpp src/greybeard_modem.cpp src/appa.cpp
  src/appa_modem.cpp src/s5066.cpp src/s5066_client.cpp
  src/gale_key.cpp src/tuner.cpp)
target_include_directories(network PUBLIC src)
target_compile_features(network PUBLIC cxx_std_17)
target_compile_definitions(network PUBLIC MARSCOM_NETWORK_ONLY)
target_link_libraries(network PUBLIC SQLite::SQLite3 Threads::Threads)
include(CTest)
if(BUILD_TESTING)
  foreach(suite IN ITEMS frame network read_cursor)
    add_executable(test_${suite} tests/test_${suite}.cpp)
    target_link_libraries(test_${suite} PRIVATE network)
    add_test(NAME ${suite} COMMAND test_${suite} "${CMAKE_CURRENT_SOURCE_DIR}/tests/services")
  endforeach()
  add_test(NAME amateur_table COMMAND ${CMAKE_COMMAND}
    -DTABLE=${CMAKE_CURRENT_SOURCE_DIR}/tests/services/amateur.json
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_amateur_table.cmake)
endif()
