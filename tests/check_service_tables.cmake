file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(check_tables expected)
  execute_process(COMMAND "${CORE}" --check-services "${WORK}" --services-unlocked
                  RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 10)
  if(NOT result EQUAL expected)
    message(FATAL_ERROR "Expected exit ${expected}, got ${result}\n${out}${err}")
  endif()
  set(refusals "${err}" PARENT_SCOPE)
endfunction()

file(GLOB tables "${FIXTURES}/*.json")
file(COPY ${tables} DESTINATION "${WORK}"
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
check_tables(0)

# Exercise the shipped binary with an otherwise valid table.
list(GET tables 0 fixture)
get_filename_component(name "${fixture}" NAME)
file(READ "${fixture}" original)
string(REPLACE [["messages": {]] [["messages": {"formats": ["PLAIN", "UNKNOWN"],]] invalid "${original}")
file(WRITE "${WORK}/${name}" "${invalid}")
check_tables(1)
string(FIND "${refusals}" "services: ${name} refused: messages.formats contains an unknown format id" found)
if(found EQUAL -1)
  message(FATAL_ERROR "Missing unknown format refusal in ${refusals}")
endif()
file(WRITE "${WORK}/${name}" "${original}")

file(WRITE "${WORK}/broken.json" "{ invalid JSON")
check_tables(1)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
check_tables(1)
file(REMOVE_RECURSE "${WORK}")
