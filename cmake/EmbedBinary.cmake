# 将二进制或脚本资源转为 C++ 只读字节数组（分块转换适配大文件，零外部脚本依赖）
if(NOT DEFINED INPUT_FILE OR NOT DEFINED OUTPUT_FILE OR NOT DEFINED SYMBOL_NAME)
  message(FATAL_ERROR "EmbedBinary.cmake requires INPUT_FILE, OUTPUT_FILE, SYMBOL_NAME")
endif()

if(NOT DEFINED NAMESPACE OR "${NAMESPACE}" STREQUAL "")
  set(NAMESPACE "dsh::ui")
endif()

file(READ "${INPUT_FILE}" _hex HEX)
string(LENGTH "${_hex}" _hex_len)
math(EXPR _byte_count "${_hex_len} / 2")

file(WRITE "${OUTPUT_FILE}"
  "// Auto-generated from ${INPUT_FILE}\n"
  "#include <cstddef>\n"
  "#include <cstdint>\n\n"
  "namespace ${NAMESPACE} {\n"
  "extern const uint8_t ${SYMBOL_NAME}[] = {\n"
)

# 按 8192 个十六进制字符（4KB）分块正则转换并追加写盘，避免大文件触发 CMake 正则栈与内存瓶颈
set(_pos 0)
set(_chunk_hex 8192)
while(_pos LESS _hex_len)
  math(EXPR _rem "${_hex_len} - ${_pos}")
  if(_rem GREATER _chunk_hex)
    set(_take ${_chunk_hex})
  else()
    set(_take ${_rem})
  endif()
  string(SUBSTRING "${_hex}" ${_pos} ${_take} _slice)
  string(REGEX REPLACE "([0-9a-fA-F][0-9a-fA-F])" "0x\\1," _bytes "${_slice}")
  file(APPEND "${OUTPUT_FILE}" "${_bytes}\n")
  math(EXPR _pos "${_pos} + ${_take}")
endwhile()

# 末尾补 0x00 哨兵字节（不计入 Size），便于文本/JS 引擎直接按 C 字符串边界零拷贝读取
file(APPEND "${OUTPUT_FILE}"
  "0x00\n"
  "};\n"
  "extern const size_t ${SYMBOL_NAME}Size = ${_byte_count}u;\n"
  "}  // namespace ${NAMESPACE}\n"
)
