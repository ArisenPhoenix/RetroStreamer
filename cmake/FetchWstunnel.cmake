# Puts wstunnel next to the GUI, for the "VPN over TCP" connection type. Without it (no
# network while configuring, another processor) that type looks for wstunnel on PATH.
option(ARCHSTREAMER_FETCH_WSTUNNEL "Download wstunnel to bundle with the GUI" ON)

set(_wst_version 11.1.0)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND WIN32)
    set(_wst_file wstunnel_${_wst_version}_windows_amd64.tar.gz)
    set(_wst_sha256 b271d076fbba92fe3d8c9b7612bf17f4ac905d68614a6c40debd73107883d75e)
    set(_wst_program wstunnel.exe)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_wst_file wstunnel_${_wst_version}_linux_amd64.tar.gz)
    set(_wst_sha256 512edf4e7bb64fc133522220123514868fae75b5bae4124b53e396787276aa23)
    set(_wst_program wstunnel)
endif()

if(ARCHSTREAMER_FETCH_WSTUNNEL AND _wst_file)
    set(_wst_dir "${CMAKE_BINARY_DIR}/wstunnel-${_wst_version}")
    set(_wst_archive "${_wst_dir}/${_wst_file}")
    set(_wst_have "")
    if(EXISTS "${_wst_archive}")
        file(SHA256 "${_wst_archive}" _wst_have)
    endif()
    if(NOT _wst_have STREQUAL _wst_sha256)
        file(DOWNLOAD
            "https://github.com/erebe/wstunnel/releases/download/v${_wst_version}/${_wst_file}"
            "${_wst_archive}" TIMEOUT 60)
        file(SHA256 "${_wst_archive}" _wst_have)
    endif()
    if(_wst_have STREQUAL _wst_sha256)
        file(ARCHIVE_EXTRACT INPUT "${_wst_archive}" DESTINATION "${_wst_dir}")
        # The archive does not mark it as a program.
        file(CHMOD "${_wst_dir}/${_wst_program}" PERMISSIONS
            OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
        add_custom_command(TARGET archstreamer_gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_wst_dir}/${_wst_program}" $<TARGET_FILE_DIR:archstreamer_gui>
            VERBATIM)
        install(PROGRAMS "${_wst_dir}/${_wst_program}" DESTINATION ${CMAKE_INSTALL_BINDIR})
        install(FILES "${_wst_dir}/LICENSE" DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/licenses/wstunnel OPTIONAL)
    else()
        file(REMOVE "${_wst_archive}")
        message(WARNING "wstunnel could not be downloaded; VPN over TCP will need it on PATH")
    endif()
endif()
