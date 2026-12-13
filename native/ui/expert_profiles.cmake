# Embed the reviewed catalog as bytes. JSON stays data, even if a contributor
# uses quotes, backslashes, non-ASCII text or CMake expressions in a description.
set(expert_catalog "${CMAKE_CURRENT_LIST_DIR}/../../expert-profiles/catalog.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${expert_catalog}")
file(SIZE "${expert_catalog}" expert_size)
if(expert_size LESS 1 OR expert_size GREATER 1048576)
  message(FATAL_ERROR "Expert catalog must be nonempty and at most 1 MiB")
endif()
file(READ "${expert_catalog}" expert_bytes HEX)
string(REGEX REPLACE "(..)" "0x\\1," expert_bytes "${expert_bytes}")
string(REPEAT "." 80 expert_line)
string(REGEX REPLACE "(${expert_line})" "\\1\n" expert_bytes "${expert_bytes}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/expert_catalog.inc" CONTENT "@expert_bytes@" @ONLY)
target_include_directories(druta_ui_session PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_sources(druta_ui_session PRIVATE expert_profile.cpp)

add_executable(druta-ui-expert-profile-test tests/expert_profile_test.cpp)
target_link_libraries(druta-ui-expert-profile-test PRIVATE druta_ui_session)
add_test(NAME druta-ui-expert-profile COMMAND druta-ui-expert-profile-test)
