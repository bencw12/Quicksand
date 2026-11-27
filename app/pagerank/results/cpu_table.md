# PageRank CPU usage, sr04 only (2026-11-13)
8 worker cores total. Two-server rows = two Nu servers on sr04 (4 kthreads each) over NIC loopback.
CPU measured over the iteration window only (from pr_sampler + T_ITER_START/END); iokerneld listed separately.

| config | iters | s/iter | time to converge | app cores used | app CPU-s/iter | app CPU-s total | + iokerneld | RSS |
|---|---|---|---|---|---|---|---|---|
| original GAP GS (OpenMP, 8 thr) | 21 | 0.87 | 18.4 s | 8.00 | 6.99 | 147 | – | 7.1 GB (pull-only) |
| blocked, 1 srv, P8 | 22 | 0.65 | 14.3 s | 7.43 | 4.82 | 106 | 1 core | 7.18 GB |
| blocked, 2 srv, P2x4thr | 22 | 0.61 | 13.3 s | 7.08 | 4.29 | 94 | 1 core | 3.50 + 3.59 GB |
| blocked, 2 srv, P4x2thr | 22 | 0.66 | 14.6 s | 7.25 | 4.81 | 106 | 1 core | 3.55 + 3.69 GB |
| blocked, 2 srv, P8x1thr | 22 | 0.82 | 18.0 s | 7.17 | 5.86 | 129 | 1 core | 3.68 + 3.85 GB |
| replicated, 2 srv, P2x4thr | 22 | 1.06 | 23.4 s | 7.51 | 8.00 | 176 | 1 core | 3.63 + 4.01 GB |
| remote, 2 srv, P2x4thr | 19 | 2.65 | 50.4 s | 6.09 | 16.14 | 307 | 1 core | 3.62 + 3.82 GB |
| remote, 2 srv, P8x1thr | 17 | 2.96 | 50.3 s | 6.39 | 18.92 | 322 | 1 core | 3.62 + 3.79 GB |

# Two real machines: sr04 + sr05, 4 kthreads each (2026-11-13)
App CPU excludes iokerneld (one spinning dataplane core per host = 2 cores here).

| config | iters | s/iter | time to converge | app CPU-s/iter | app CPU-s total | RSS sr04 + sr05 |
|---|---|---|---|---|---|---|
| blocked P2x4 (2 runs) | 22 | 0.594 | 13.1 s | 4.08 | 90 | 3.60 + 3.51 GB |
| blocked P4x2 | 22 | 0.647 | 14.2 s | 4.59 | 101 | 3.69 + 3.56 GB |
| blocked P8x1 | 22 | 0.779 | 17.1 s | 5.51 | 121 | 3.85 + 3.68 GB |
| replicated P2x4 | 22 | 1.021 | 22.5 s | 7.58 | 167 | 4.01 + 3.64 GB |
| remote P2x4 | 21 | 2.392 | 50.2 s | 14.81 | 311 | 3.82 + 3.62 GB |
| remote P8x1 | 16 | 2.697 | 43.2 s | 17.52 | 280 | 3.79 + 3.62 GB |

Blocked P2x4, one server (8 kthreads) vs two machines: 0.538 -> 0.594 s/iter, 3.99 -> 4.08 app CPU-s/iter (+2%), + one extra iokerneld core.
