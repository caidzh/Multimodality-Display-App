if(NOT DEFINED INPUT_FILE OR NOT DEFINED OUTPUT_FILE OR
   NOT DEFINED EMBED_FUNCTION)
  message(FATAL_ERROR
    "embed_spirv.cmake requires INPUT_FILE, OUTPUT_FILE, and EMBED_FUNCTION")
endif()
if(NOT EMBED_FUNCTION MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
  message(FATAL_ERROR "invalid embedded shader function name: ${EMBED_FUNCTION}")
endif()
if(NOT EXISTS "${INPUT_FILE}")
  message(FATAL_ERROR "SPIR-V input does not exist: ${INPUT_FILE}")
endif()

file(SIZE "${INPUT_FILE}" shader_byte_count)
if(shader_byte_count LESS 4)
  message(FATAL_ERROR "SPIR-V input is empty or truncated: ${INPUT_FILE}")
endif()
math(EXPR shader_size_remainder "${shader_byte_count} % 4")
if(NOT shader_size_remainder EQUAL 0)
  message(FATAL_ERROR "SPIR-V input size is not a multiple of four: ${INPUT_FILE}")
endif()

file(READ "${INPUT_FILE}" shader_hex HEX)
string(TOLOWER "${shader_hex}" shader_hex)
string(SUBSTRING "${shader_hex}" 0 8 shader_magic_bytes)
if(shader_magic_bytes STREQUAL "03022307")
  set(shader_little_endian TRUE)
elseif(shader_magic_bytes STREQUAL "07230203")
  set(shader_little_endian FALSE)
else()
  message(FATAL_ERROR "SPIR-V input has an invalid magic number: ${INPUT_FILE}")
endif()

math(EXPR shader_word_count "${shader_byte_count} / 4")
math(EXPR shader_last_word "${shader_word_count} - 1")
set(shader_words "")
foreach(word_index RANGE 0 ${shader_last_word})
  math(EXPR word_offset "${word_index} * 8")
  string(SUBSTRING "${shader_hex}" ${word_offset} 8 word_bytes)
  if(shader_little_endian)
    string(SUBSTRING "${word_bytes}" 0 2 byte_0)
    string(SUBSTRING "${word_bytes}" 2 2 byte_1)
    string(SUBSTRING "${word_bytes}" 4 2 byte_2)
    string(SUBSTRING "${word_bytes}" 6 2 byte_3)
    set(word_hex "${byte_3}${byte_2}${byte_1}${byte_0}")
  else()
    set(word_hex "${word_bytes}")
  endif()
  string(APPEND shader_words "    0x${word_hex}U,\n")
endforeach()

get_filename_component(output_directory "${OUTPUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${output_directory}")
file(WRITE "${OUTPUT_FILE}"
"// Generated SPIR-V words; do not edit.\n"
"#include \"mmd/vulkan_shaders.hpp\"\n"
"\n"
"namespace mmd::vulkan::embedded_shaders {\n"
"namespace {\n"
"\n"
"constexpr std::uint32_t kSpirvWords[] = {\n"
"${shader_words}"
"};\n"
"\n"
"}  // namespace\n"
"\n"
"std::span<const std::uint32_t> ${EMBED_FUNCTION}() noexcept {\n"
"  return std::span<const std::uint32_t>(kSpirvWords);\n"
"}\n"
"\n"
"}  // namespace mmd::vulkan::embedded_shaders\n")
