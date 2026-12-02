string(TIMESTAMP run "%Y%m%d%H%M%S")
string(RANDOM LENGTH 6 suffix)
set(out "${CMAKE_CURRENT_BINARY_DIR}/recording-fixture-${run}-${suffix}")
file(MAKE_DIRECTORY "${out}")

execute_process(COMMAND "${ffmpeg}" -hide_banner -loglevel error -f lavfi -i testsrc2=size=320x180:rate=50
  -t 0.6 -c:v libx264 -preset ultrafast -tune zerolatency -g 15 -bf 0 -f h264 "${out}/fixture.h264"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${ffmpeg}" -hide_banner -loglevel error -f lavfi -i sine=sample_rate=48000
  -t 0.7 -ac 2 -c:a libopus -frame_duration 20 "${out}/fixture.ogg" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${program}" "${out}/fixture.h264" "${out}/fixture.ogg" "${out}/clips"
  COMMAND_ERROR_IS_FATAL ANY)
