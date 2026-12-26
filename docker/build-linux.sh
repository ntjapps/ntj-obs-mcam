#!/bin/bash
# Runs inside the Linux container.
#   /src   the project (read only)
#   /out   result
# Builds with -Wall -Wextra -Werror, runs the unit tests, then runs the plugin
# in a real libobs against the fake phone, and the doctor, and makes the packages.
set -euo pipefail

work=$(mktemp -d /tmp/ntj-linux.XXXXXX)
obs_version=$(pkg-config --modversion libobs 2>/dev/null || dpkg-query -W -f='${Version}' libobs-dev)
echo "== libobs headers: $obs_version"

cmake -S /src -B "$work/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-Werror" \
  -DNTJ_BUILD_HEADLESS_TEST=ON \
  -DCMAKE_INSTALL_PREFIX=/out/linux
cmake --build "$work/build" -j2
cmake --install "$work/build" --strip

echo "== unit tests"
timeout 120 "$work/build/unit_tests"
timeout 120 "$work/build/doctor_unit_tests"
timeout 120 "$work/build/platform_test"
timeout 120 "$work/build/ndi_clock_test"
timeout 120 "$work/build/ndi_output_logic_test"
timeout 120 "$work/build/whip_logic_test"
python3 -I /src/tests/make_png_cases.py "$work/png-cases.bin"
timeout 120 "$work/build/net_picture_test" "$work/png-cases.bin"
timeout 120 "$work/build/ndi_runtime_test" "$work/build/fake_ndi" "$work/build/fake_ndi_v5"

echo "== NDI camera and NDI output in a real libobs, on a stand-in NDI library"
timeout 420 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/ndi_camera_test" fake "$work/build/fake_ndi"
timeout 120 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/ndi_camera_test" fake "$work/build/fake_ndi" distroav-first
timeout 420 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/ndi_output_test" "$work/build/fake_ndi"

echo "== Send program by WHIP in a real libobs, against a fake WHIP server, while OBS records"
python3 -I /src/tests/fake_whip.py --port 18090 &
whip_pid=$!
trap 'kill $whip_pid 2>/dev/null || true' EXIT
sleep 1
timeout 400 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/whip_output_test" 18090 \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-x264.so /usr/share/obs/obs-plugins/obs-x264 \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-ffmpeg.so /usr/share/obs/obs-plugins/obs-ffmpeg \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-ffmpeg/obs-ffmpeg-mux
kill $whip_pid

echo "== integration test against the fake phone, in a real libobs"
port=18080
python3 -I /src/tests/fake_phone.py --port "$port" > "$work/phone.log" 2>&1 &
phone_pid=$!
trap 'kill $phone_pid 2>/dev/null || true' EXIT
sleep 1
timeout 420 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/headless_test" \
  /out/linux/ntj-obs-mcam/bin/64bit/ntj-obs-mcam.so \
  /out/linux/ntj-obs-mcam/data \
  "$port" "$work/build/fake_ndi"

echo "== SRT test: OBS's real Media Source and a real stream"
timeout 180 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/srt_test" \
  /out/linux/ntj-obs-mcam/bin/64bit/ntj-obs-mcam.so \
  /out/linux/ntj-obs-mcam/data \
  "$port" \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-ffmpeg.so \
  /usr/share/obs/obs-plugins/obs-ffmpeg

echo "== network picture with transparency in a real libobs, against a sender written for the test"
timeout 240 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/net_picture_headless_test" \
  /out/linux/ntj-obs-mcam/bin/64bit/ntj-obs-mcam.so \
  /out/linux/ntj-obs-mcam/data \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-filters.so /usr/share/obs/obs-plugins/obs-filters \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-transitions.so /usr/share/obs/obs-plugins/obs-transitions

# The doctor: the plugin and a second copy of the doctor module (the test's, playing NTJ Vertical) in a real libobs,
# with a stand-in for OBS's window. Once with the same version in both, once with the test's copy newer.
for scenario in tie newer; do
  echo "== doctor test, scenario: $scenario"
  timeout 240 xvfb-run -a -s "-screen 0 1280x720x24" \
    "$work/build/doctor_headless_test" \
    /out/linux/ntj-obs-mcam/bin/64bit/ntj-obs-mcam.so \
    /out/linux/ntj-obs-mcam/data \
    "$scenario" \
    /usr/lib/x86_64-linux-gnu/obs-plugins/obs-x264.so \
    /usr/share/obs/obs-plugins/obs-x264
done

echo "== packages"
bash /src/packaging/linux/package.sh /out/linux "" /out
rm -rf "$work"
