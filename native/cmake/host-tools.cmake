# The build's own programs: druta-check-imports and druta-pack-translations,
# usable as the COMMAND of a custom command. They run on the building machine.
# A cross build therefore compiles them with a native compiler
# (DRUTA_HOST_CXX, found on PATH) instead of the toolchain's; without one the
# targets do not exist and the caller decides whether it can do without.
if(TARGET druta-check-imports)
  return()
endif()
get_filename_component(_native "${CMAKE_CURRENT_LIST_DIR}" DIRECTORY)
set(_tools_dir "${CMAKE_BINARY_DIR}/host-tools")  # apart from the audited binaries
set(_check-imports_sources "${_native}/tools/check_imports.cpp" "${_native}/src/core/sha256.cpp")
set(_pack-translations_sources "${_native}/tools/pack_translations.cpp")

if(CMAKE_CROSSCOMPILING)
  find_program(DRUTA_HOST_CXX NAMES c++ g++ clang++ DOC "Native C++17 compiler for the build's own tools")
  if(NOT DRUTA_HOST_CXX)
    return()
  endif()
endif()
foreach(_tool check-imports pack-translations)
  if(CMAKE_CROSSCOMPILING)
    # Not named like the target: CMake would take the file for the imported
    # program itself and drop the rule that makes it.
    set(_program "${_tools_dir}/${_tool}")
    if(CMAKE_HOST_WIN32)
      string(APPEND _program ".exe")
    endif()
    add_custom_command(OUTPUT "${_program}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_tools_dir}"
      COMMAND ${DRUTA_HOST_CXX} -std=c++17 -O1 -I "${_native}/src" -isystem "${_native}/ui/vendor/json"
              ${_${_tool}_sources} -o "${_program}"
      DEPENDS ${_${_tool}_sources} VERBATIM)
    add_custom_target(druta-${_tool}-build DEPENDS "${_program}")
    add_executable(druta-${_tool} IMPORTED GLOBAL)
    set_target_properties(druta-${_tool} PROPERTIES IMPORTED_LOCATION "${_program}")
    add_dependencies(druta-${_tool} druta-${_tool}-build)
  else()
    add_executable(druta-${_tool} EXCLUDE_FROM_ALL ${_${_tool}_sources})
    target_include_directories(druta-${_tool} PRIVATE "${_native}/src")
    target_include_directories(druta-${_tool} SYSTEM PRIVATE "${_native}/ui/vendor/json")
    target_compile_features(druta-${_tool} PRIVATE cxx_std_17)
    set_target_properties(druta-${_tool} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${_tools_dir}" OUTPUT_NAME ${_tool})
    if(TARGET druta_options)
      target_link_libraries(druta-${_tool} PRIVATE druta_options)
    elseif(MSVC)
      target_compile_options(druta-${_tool} PRIVATE /W4 /WX /permissive- /utf-8)
    endif()
  endif()
endforeach()
