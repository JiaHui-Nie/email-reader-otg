cmake_minimum_required(VERSION 3.24)
project(LocalEmailReader VERSION 1.1 LANGUAGES C CXX)

option(EMAIL_BUNDLED_CURL "Build a pinned, static libcurl instead of using an installed library" ${WIN32})
option(EMAIL_STATIC_RUNTIME "Link the Windows compiler runtime statically" ${WIN32})
if(MSVC AND EMAIL_STATIC_RUNTIME)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Threads REQUIRED)
if(EMAIL_BUNDLED_CURL)
  # Function scope keeps libcurl's build options separate from the application's.
  function(email_build_curl)
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_STATIC_LIBS ON)
    set(BUILD_CURL_EXE OFF)
    set(BUILD_TESTING OFF)
    set(BUILD_LIBCURL_DOCS OFF)
    set(BUILD_MISC_DOCS OFF)
    set(ENABLE_CURL_MANUAL OFF)
    set(CURL_DISABLE_INSTALL ON)
    set(CURL_STATIC_CRT ${EMAIL_STATIC_RUNTIME})
    set(CURL_USE_LIBPSL OFF)
    set(CURL_USE_LIBSSH2 OFF)
    set(CURL_ZLIB OFF CACHE STRING "Disable unused IMAP compression dependency" FORCE)
    set(CURL_BROTLI OFF CACHE STRING "Disable unused IMAP compression dependency" FORCE)
    set(CURL_ZSTD OFF CACHE STRING "Disable unused IMAP compression dependency" FORCE)
    set(USE_LIBIDN2 OFF)
    set(USE_NGHTTP2 OFF)
    # HTTP stays enabled because HTTP proxies require it for CONNECT tunneling.
    foreach(protocol DICT FILE FTP GOPHER LDAP LDAPS MQTT RTSP SMB SMTP TELNET TFTP)
      set(CURL_DISABLE_${protocol} ON)
    endforeach()
    # IMAP and POP3 are the mail backends; HTTP stays enabled for proxy CONNECT tunnels.
    set(CURL_DISABLE_IMAP OFF)
    set(CURL_DISABLE_POP3 OFF)
    if(WIN32)
      set(CURL_USE_SCHANNEL ON)
      set(CURL_USE_OPENSSL OFF)
    endif()
    FetchContent_Declare(curl
      URL https://curl.se/download/curl-8.24.0.tar.xz
      URL_HASH SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(curl)
  endfunction()
  email_build_curl()
else()
  find_package(CURL 7.68 REQUIRED)
endif()

add_executable(email src/main.cpp)
target_compile_features(email PRIVATE cxx_std_17)
set_target_properties(email PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(email PRIVATE CURL::libcurl Threads::Threads)
if(WIN32)
  target_compile_definitions(email PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(email PRIVATE ws2_32 shell32)
else()
  find_package(Iconv REQUIRED)
  target_link_libraries(email PRIVATE Iconv::Iconv)
endif()
if(MSVC)
  target_compile_options(email PRIVATE /utf-8 /W4 /EHsc /bigobj)
else()
  target_compile_options(email PRIVATE -Wall -Wextra -Wpedantic)
  if(MINGW)
    target_link_options(email PRIVATE -municode)
    if(EMAIL_STATIC_RUNTIME)
      target_link_options(email PRIVATE -static)
    endif()
  endif()
endif()

add_custom_target(email_resources ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/web" "$<TARGET_FILE_DIR:email>/web"
  COMMAND ${CMAKE_COMMAND}
    "-DSOURCE_CONFIG=${CMAKE_CURRENT_SOURCE_DIR}/config.ini"
    "-DTARGET_DIRECTORY=$<TARGET_FILE_DIR:email>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyConfig.cmake"
  VERBATIM)
add_dependencies(email email_resources)

include(CTest)
if(BUILD_TESTING)
  find_package(Python3 3.8 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME email_integration
      COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.py" --exe $<TARGET_FILE:email>)
    set_tests_properties(email_integration PROPERTIES TIMEOUT 120)
    add_test(NAME email_html_preview
      COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/preview.py")
    set_tests_properties(email_html_preview PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
  endif()
endif()

install(TARGETS email RUNTIME DESTINATION .)
install(DIRECTORY web DESTINATION .)
install(FILES third_party/httplib-LICENSE.txt third_party/json-LICENSE.txt third_party/curl-LICENSE.txt DESTINATION licenses)
# Installation leaves account configuration to the user; builds seed it only when missing.
