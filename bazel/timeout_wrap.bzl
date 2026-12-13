"""The coop::io::Timeout(Handle&, time::Interval) symbols used by test linkers."""

# CMake also reads these assignments. Keep each symbol on a single line.
TIMEOUT_LIBCXX = "_ZN4coop2io7TimeoutERNS0_6HandleENSt3__16chrono8durationIxNS3_5ratioILl1ELl1000000EEEEE"
TIMEOUT_LIBSTDCXX = "_ZN4coop2io7TimeoutERNS0_6HandleENSt6chrono8durationIlSt5ratioILl1ELl1000000EEEE"
