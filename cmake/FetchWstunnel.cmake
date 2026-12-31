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

# Leaves `out` empty when the file is missing or cannot be read. file(SHA256) stops the whole
# configure instead, and antivirus software can block a file that has just been written.
function(_wst_hash path out)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E sha256sum "${path}"
        RESULT_VARIABLE failed OUTPUT_VARIABLE line ERROR_QUIET)
    if(NOT failed AND line MATCHES "^([0-9a-f]+) ")
        set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    else()
        set(${out} "" PARENT_SCOPE)
    endif()
endfunction()

if(ARCHSTREAMER_FETCH_WSTUNNEL AND _wst_file)
    set(_wst_dir "${CMAKE_BINARY_DIR}/wstunnel-${_wst_version}")
    set(_wst_archive "${_wst_dir}/${_wst_file}")
    set(_wst_problem "")
    _wst_hash("${_wst_archive}" _wst_have)
    if(NOT _wst_have STREQUAL _wst_sha256)
        # A blocked file from an earlier try would stop the download.
        file(REMOVE "${_wst_archive}")
        file(DOWNLOAD
            "https://github.com/erebe/wstunnel/releases/download/v${_wst_version}/${_wst_file}"
            "${_wst_archive}" TIMEOUT 60 STATUS _wst_status)
        list(GET _wst_status 0 _wst_code)
        list(GET _wst_status 1 _wst_reason)
        _wst_hash("${_wst_archive}" _wst_have)
        if(NOT _wst_code EQUAL 0)
            set(_wst_problem "could not be downloaded (${_wst_reason})")
        elseif(_wst_have STREQUAL "")
            set(_wst_problem "was downloaded but cannot be read; antivirus software may have blocked it")
        elseif(NOT _wst_have STREQUAL _wst_sha256)
            set(_wst_problem "was downloaded but is not the expected file (its checksum differs)")
        endif()
    endif()
    if(NOT _wst_problem)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${_wst_archive}"
            WORKING_DIRECTORY "${_wst_dir}" RESULT_VARIABLE _wst_failed ERROR_QUIET)
        # Reading the program back shows whether it was blocked as it was unpacked.
        _wst_hash("${_wst_dir}/${_wst_program}" _wst_have)
        if(_wst_failed OR _wst_have STREQUAL "")
            set(_wst_problem "could not be unpacked; antivirus software may have blocked it")
        endif()
    endif()
    if(NOT _wst_problem)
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
        message(WARNING "wstunnel ${_wst_problem}. The build goes on without it; "
            "VPN over TCP will need it on PATH.")
    endif()
endif()
