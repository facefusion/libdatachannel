# Adds rtcGetBuildVersion() to the library, returning "libdatachannel <version> @ <commit>".
# Usage: cmake -B build -DCMAKE_PROJECT_libdatachannel_INCLUDE=<path to this file>
# The commit is read from git when CMake configures. Set RTC_COMMIT to build without git.

if(NOT RTC_COMMIT)
	execute_process(COMMAND git describe --always --abbrev=8 --dirty --exclude=*
		WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
		OUTPUT_VARIABLE RTC_COMMIT
		OUTPUT_STRIP_TRAILING_WHITESPACE
		COMMAND_ERROR_IS_FATAL ANY)
endif()

file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/build_version.cpp @ONLY CONTENT [[
#include "rtc/rtc.h"

extern "C" RTC_C_EXPORT const char *rtcGetBuildVersion() {
	return "libdatachannel @PROJECT_VERSION@ @ @RTC_COMMIT@";
}
]])

cmake_language(DEFER CALL target_sources datachannel PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/build_version.cpp)
