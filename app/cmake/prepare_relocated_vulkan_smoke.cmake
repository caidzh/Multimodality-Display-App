foreach(required_variable IN ITEMS
        SOURCE_EXECUTABLE RELOCATED_EXECUTABLE FORBIDDEN_SHADER_DIRECTORY)
  if(NOT DEFINED ${required_variable} OR "${${required_variable}}" STREQUAL "")
    message(FATAL_ERROR
      "prepare_relocated_vulkan_smoke.cmake requires ${required_variable}")
  endif()
endforeach()
if(NOT EXISTS "${SOURCE_EXECUTABLE}")
  message(FATAL_ERROR "Vulkan smoke executable does not exist: ${SOURCE_EXECUTABLE}")
endif()

get_filename_component(relocation_directory "${RELOCATED_EXECUTABLE}" DIRECTORY)
file(MAKE_DIRECTORY "${relocation_directory}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different
          "${SOURCE_EXECUTABLE}" "${RELOCATED_EXECUTABLE}"
  RESULT_VARIABLE copy_result
  ERROR_VARIABLE copy_error
)
if(NOT copy_result EQUAL 0)
  message(FATAL_ERROR
    "could not copy the Vulkan smoke executable for relocation testing: ${copy_error}")
endif()

# Search bytes directly with CMake so this check has no dependency on `strings`
# or another platform-specific binary-inspection tool. An old path-macro build
# contains this exact build-tree directory in its shader filename literals.
file(READ "${RELOCATED_EXECUTABLE}" executable_hex HEX)
string(HEX "${FORBIDDEN_SHADER_DIRECTORY}" forbidden_shader_directory_hex)
string(TOLOWER "${executable_hex}" executable_hex)
string(TOLOWER "${forbidden_shader_directory_hex}"
       forbidden_shader_directory_hex)
string(FIND "${executable_hex}" "${forbidden_shader_directory_hex}"
       forbidden_path_offset)
if(NOT forbidden_path_offset EQUAL -1)
  message(FATAL_ERROR
    "relocated Vulkan smoke executable retains the intermediate shader path: "
    "${FORBIDDEN_SHADER_DIRECTORY}")
endif()
