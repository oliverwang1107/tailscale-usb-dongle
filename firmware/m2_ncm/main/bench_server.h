#pragma once
#include <stddef.h>
// Throughput services. Client: bench/usb/usb_bench.py
//   UDP 5000  control: one text command per datagram, text answer (stats, cpu, timer <s>, download, replug, ...)
//   TCP 5001  sink: counts until the client half-closes, then answers "<bytes> <microseconds>\n"
//   TCP 5002  source: client sends "<seconds>\n", the stick sends for that long and closes
//   TCP 5003  echo
//   TCP 5004  tunnel model: client sends "<udp port>\n" then data; every 1240 bytes come back as one 1340-byte UDP datagram
//   UDP 5005  sink: "DATA"+seq counted, "STAT" answered with "<datagrams> <bytes> <microseconds>", "RSET" clears
//   UDP 5006  source: "<payload bytes> <seconds> <bits per second, 0 = maximum>" starts a run
void bench_server_start(void);
void bench_command(const char *line, char *reply, size_t reply_len);
