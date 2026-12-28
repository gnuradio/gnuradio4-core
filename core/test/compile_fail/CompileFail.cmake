# Builds TARGET of BUILD_DIR, a program that must not compile, and passes when the compiler reports an error for each
# of GUARD_TEXTS, a list of regular expressions, each from the start of a static_assert's message. A text listed twice
# needs two errors: one static_assert may refuse two of the program's types.
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --target "${TARGET}" --config "${CONFIG}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _output
  ERROR_VARIABLE _output)

set(_missing "")
set(_texts ${GUARD_TEXTS})
list(REMOVE_DUPLICATES _texts)
foreach(_text IN LISTS _texts)
  set(_expected ${GUARD_TEXTS})
  list(FILTER _expected INCLUDE REGEX "^${_text}$")
  list(LENGTH _expected _expectedCount)
  # an error has the message after a colon, and the quoted source line has it after a quotation mark
  string(REGEX MATCHALL ": ${_text}" _errors "${_output}")
  list(LENGTH _errors _errorCount)
  if(_errorCount LESS _expectedCount)
    string(APPEND _missing "\n  ${_text}")
  endif()
endforeach()

if(_result EQUAL 0)
  message(FATAL_ERROR "${TARGET} compiled")
elseif(_missing)
  message("${_output}\nThe build reports too few errors with the text of these guards:${_missing}")
  message(FATAL_ERROR "${TARGET} did not show every guard")
endif()
