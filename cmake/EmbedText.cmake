# Converts a text file into a C++ header containing a byte array.
# Usage: cmake -DINPUT=<file> -DOUTPUT=<header> -DSYMBOL=<name> -P EmbedText.cmake
if(NOT SYMBOL)
    set(SYMBOL kStudioPlugin)
endif()
file(READ "${INPUT}" HEX_CONTENT HEX)
string(LENGTH "${HEX_CONTENT}" HEX_LENGTH)
math(EXPR BYTE_COUNT "${HEX_LENGTH} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," BYTES "${HEX_CONTENT}")
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){32})" "\\1\n" BYTES "${BYTES}")
get_filename_component(OUT_DIR "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${OUT_DIR}")
file(WRITE "${OUTPUT}" "#pragma once\n// Generated from ${INPUT}. Do not edit.\n#include <cstddef>\nnamespace s2r::embedded {\ninline constexpr unsigned char ${SYMBOL}[] = {\n${BYTES}0x00};\ninline constexpr std::size_t ${SYMBOL}Size = ${BYTE_COUNT};\n}\n")
