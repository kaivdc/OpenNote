cmake_minimum_required(VERSION 3.24)
if(POLICY CMP0207)
    cmake_policy(SET CMP0207 NEW)
endif()

file(REAL_PATH "${runtime}" runtime)
set(CMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM "windows+pe")
set(CMAKE_GET_RUNTIME_DEPENDENCIES_TOOL "objdump")
set(CMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND "${runtime}/objdump.exe")
file(GET_RUNTIME_DEPENDENCIES
    EXECUTABLES "${bundle}/OpenNoteClient.exe" "${bundle}/OpenNoteServer.exe"
    DIRECTORIES "${runtime}"
    PRE_EXCLUDE_REGEXES "^(api|ext)-ms-win-"
    POST_EXCLUDE_REGEXES "[/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\]"
    RESOLVED_DEPENDENCIES_VAR resolved
    UNRESOLVED_DEPENDENCIES_VAR missing
    CONFLICTING_DEPENDENCIES_PREFIX conflicting
)
if(missing OR conflicting_FILENAMES)
    message(FATAL_ERROR "Missing or ambiguous Windows runtime dependencies: ${missing} ${conflicting_FILENAMES}")
endif()
string(TOLOWER "${runtime}" prefix)
foreach(dependency IN LISTS resolved)
    file(REAL_PATH "${dependency}" dependency)
    string(TOLOWER "${dependency}" path)
    cmake_path(IS_PREFIX prefix "${path}" NORMALIZE from_sdk)
    if(NOT from_sdk)
        message(FATAL_ERROR "Runtime dependency is outside the UCRT64 toolchain: ${dependency}")
    endif()
    file(COPY "${dependency}" DESTINATION "${bundle}")
endforeach()
