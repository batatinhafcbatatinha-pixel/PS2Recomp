# FetchContent PATCH_COMMAND for raylib (run in its source folder): InitAudioDevice opens the sound output the player
# chose in the launcher instead of always the system default. The runtime writes the device's name into
# rlPreferredPlaybackDevice before InitAudioDevice ("" keeps the default); raudio.c looks it up among miniaudio's
# playback devices. Safe to run again (it does nothing once applied); if raylib's code moved, it only warns.
set(file "src/raudio.c")
file(READ "${file}" text)
if(text MATCHES "rlPreferredPlaybackDevice")
    return()
endif()

set(anchor "config.playback.pDeviceID = NULL;  // NULL for the default playback AUDIO.System.device")
set(entry "void InitAudioDevice(void)")
string(FIND "${text}" "${anchor}" at)
string(FIND "${text}" "${entry}" entry_at)
if(at EQUAL -1 OR entry_at EQUAL -1)
    message(WARNING "raylib's raudio.c changed: the sound output chosen in the launcher will not be used")
    return()
endif()

set(global [==[// port-launcher: the sound output the player chose (its name), set before InitAudioDevice; "" = the default.
char rlPreferredPlaybackDevice[256] = { 0 };

]==])
set(pick [==[
    ma_device_id rlChosenDevice;
    if (rlPreferredPlaybackDevice[0] != '\0')
    {
        ma_device_info *rlInfos = NULL;
        ma_uint32 rlCount = 0;
        if (ma_context_get_devices(&AUDIO.System.context, &rlInfos, &rlCount, NULL, NULL) == MA_SUCCESS)
        {
            for (ma_uint32 i = 0; i < rlCount; i++)
            {
                if (strcmp(rlInfos[i].name, rlPreferredPlaybackDevice) == 0)
                {
                    rlChosenDevice = rlInfos[i].id;
                    config.playback.pDeviceID = &rlChosenDevice;
                    TRACELOG(LOG_INFO, "AUDIO: Output chosen in the launcher: %s", rlInfos[i].name);
                    break;
                }
            }
        }
        if (config.playback.pDeviceID == NULL) TRACELOG(LOG_WARNING, "AUDIO: Output %s not found, using the default", rlPreferredPlaybackDevice);
    }
]==])

# after the anchor's line (the file may have CRLF line ends)
string(SUBSTRING "${text}" ${at} -1 rest)
string(FIND "${rest}" "\n" eol)
math(EXPR cut "${at} + ${eol} + 1")
string(SUBSTRING "${text}" 0 ${cut} head)
string(SUBSTRING "${text}" ${cut} -1 tail)
set(text "${head}${pick}${tail}")
# the global before InitAudioDevice
string(FIND "${text}" "${entry}" entry_at)
string(SUBSTRING "${text}" 0 ${entry_at} head)
string(SUBSTRING "${text}" ${entry_at} -1 tail)
file(WRITE "${file}" "${head}${global}${tail}")
message(STATUS "raylib: InitAudioDevice opens the sound output chosen in the launcher")
