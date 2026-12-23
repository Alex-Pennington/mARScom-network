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
  # Core::sis_in alone, from the host section it shares with handle_rx, which
  # needs the whole appliance host.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS host/receive.inc)
  file(READ host/receive.inc receive)
  string(FIND "${receive}" "void Core::sis_in(" from)
  string(FIND "${receive}" "void Core::handle_rx(" to)
  if(NOT from EQUAL 0 OR NOT to GREATER 0)
    message(FATAL_ERROR "host/receive.inc no longer starts with Core::sis_in, then Core::handle_rx")
  endif()
  string(SUBSTRING "${receive}" 0 ${to} sis_in)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sis_sender/sis_in.inc" CONTENT "${sis_in}")
  add_executable(test_sis_sender tests/test_sis_sender.cpp)
  target_include_directories(test_sis_sender PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/sis_sender")
  target_link_libraries(test_sis_sender PRIVATE network)
  add_test(NAME sis_sender COMMAND test_sis_sender)
  add_test(NAME amateur_table COMMAND ${CMAKE_COMMAND}
    -DTABLE=${CMAKE_CURRENT_SOURCE_DIR}/tests/services/amateur.json
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_amateur_table.cmake)
endif()
