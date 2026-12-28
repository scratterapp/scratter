if(WIN32)
    include(FetchContent)

    # block() keeps CMAKE_SKIP_INSTALL_RULES to nghttp2's own directories, so it isn't installed
    # with Scratter.
    FetchContent_Declare(
        nghttp2
        # v1.71.0, by commit.
        URL https://github.com/nghttp2/nghttp2/archive/80dcb8140af050fac91a7e6af4fc6dd013404bd1.tar.gz
        URL_HASH SHA256=9af1a23010509f5d8218643336ea3ee1aaf9f2ad26d1fe352af72e3fe17d6de2
        SYSTEM
        EXCLUDE_FROM_ALL
    )
    block(PROPAGATE nghttp2_SOURCE_DIR)
        set(CMAKE_SKIP_INSTALL_RULES ON)
        set(ENABLE_LIB_ONLY ON)
        set(ENABLE_DOC OFF)
        set(ENABLE_FAILMALLOC OFF)
        set(BUILD_SHARED_LIBS OFF)
        set(BUILD_STATIC_LIBS ON)
        set(BUILD_TESTING OFF)
        FetchContent_MakeAvailable(nghttp2)
    endblock()

    # Plain variables, not cache entries: curl's option()s take them (CMP0077) and they stay in this
    # directory.
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_STATIC_LIBS ON)
    set(BUILD_CURL_EXE OFF)
    set(BUILD_TESTING OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_LIBCURL_DOCS OFF)
    set(BUILD_MISC_DOCS OFF)
    set(ENABLE_CURL_MANUAL OFF)
    set(CURL_DISABLE_INSTALL ON)
    # HTTP and HTTPS only: less code facing the network.
    foreach(protocol DICT FILE FTP GOPHER IMAP LDAP LDAPS MQTT POP3 IPFS RTSP SMB SMTP TELNET
                     TFTP WEBSOCKETS)
        set(CURL_DISABLE_${protocol} ON)
    endforeach()
    set(CURL_USE_SCHANNEL ON)
    set(CURL_USE_OPENSSL OFF)
    set(CURL_USE_LIBPSL OFF)
    set(CURL_USE_LIBSSH2 OFF)
    # Cache entries because curl asks for CMake 3.18, where find_path() and find_library() ignore
    # plain variables (CMP0125).
    set(USE_NGHTTP2 ON)
    set(NGHTTP2_USE_STATIC_LIBS ON)
    set(NGHTTP2_INCLUDE_DIR "${nghttp2_SOURCE_DIR}/lib/includes" CACHE INTERNAL "")
    set(NGHTTP2_LIBRARY nghttp2_static CACHE INTERNAL "")
    set(USE_LIBIDN2 OFF)
    # Cache strings in curl, which plain variables don't override. AUTO would link whatever the
    # build machine has.
    set(CURL_ZLIB OFF CACHE STRING "" FORCE)
    set(CURL_BROTLI OFF CACHE STRING "" FORCE)
    set(CURL_ZSTD OFF CACHE STRING "" FORCE)
    FetchContent_Declare(
        curl
        # curl-8_23_0, by commit.
        URL https://github.com/curl/curl/archive/3163ec065643ba20709f190111f42c3e1fe95273.tar.gz
        URL_HASH SHA256=9dc0b74994d293d99dd57ec46193b8c9017298b8bc2481d026ef5a2b5edeb759
        SYSTEM
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(curl)
    set(AM_CURL_TARGET CURL::libcurl_static)
else()
    find_package(PkgConfig REQUIRED)
    # 7.85 for CURLOPT_PROTOCOLS_STR.
    pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl>=7.85)
    set(AM_CURL_TARGET PkgConfig::CURL)
endif()

include(FetchContent)
set(SIMDJSON_EXCEPTIONS OFF CACHE BOOL "" FORCE)
set(SIMDJSON_ENABLE_THREADS OFF CACHE BOOL "" FORCE) # only parse_many() uses a thread
FetchContent_Declare(
    simdjson
    # v4.6.11, by commit.
    URL https://github.com/simdjson/simdjson/archive/f5de14f09256982933af2849beb43778bd421ca7.tar.gz
    URL_HASH SHA256=9157ef4acb368d727873b4dd592f7b1d67d19fcb9201e8bc5a6b093e54e5171a
    SYSTEM
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(simdjson)

add_library(am_net STATIC
    catalog_parser.cpp
    developer_token.cpp
    http_client.cpp
    music_api.cpp
    token_update.cpp
)
target_link_libraries(am_net PUBLIC am_pal am_common PRIVATE ${AM_CURL_TARGET} simdjson::simdjson)
am_enable_warnings(am_net)

# Where the daemon downloads its developer token from (#406), and the Apple team it has to name.
# Empty: it downloads nothing, and `amapi token import` is the only way to get one.
set(AM_TOKEN_URL "" CACHE STRING "https address of the public developer token file")
set(AM_TOKEN_TEAM "" CACHE STRING "Apple team ID the downloaded developer token has to name")
if((AM_TOKEN_URL AND NOT AM_TOKEN_TEAM) OR (AM_TOKEN_TEAM AND NOT AM_TOKEN_URL))
    message(FATAL_ERROR "AM_TOKEN_URL and AM_TOKEN_TEAM go together: set both or neither.")
endif()
if(AM_TOKEN_URL AND NOT AM_TOKEN_URL MATCHES "^https://[^/]")
    message(FATAL_ERROR "AM_TOKEN_URL has to start with https://")
endif()
set_source_files_properties(token_update.cpp PROPERTIES COMPILE_DEFINITIONS
    "AM_TOKEN_URL=\"${AM_TOKEN_URL}\";AM_TOKEN_TEAM=\"${AM_TOKEN_TEAM}\"")
