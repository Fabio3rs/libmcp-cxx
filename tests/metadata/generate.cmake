execute_process(COMMAND "${GENERATOR}" "${INPUT}"
  OUTPUT_VARIABLE _generated
  RESULT_VARIABLE _status)
if(NOT _status EQUAL 0)
  message(FATAL_ERROR "Generating MCP metadata failed: ${_status}")
endif()
file(WRITE "${OUTPUT}" "${_generated}")
