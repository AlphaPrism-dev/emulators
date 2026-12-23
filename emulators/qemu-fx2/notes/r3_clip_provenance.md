# Round-3 clip provenance (md5 -> run folder -> binary -> ES)

Written in round 4 by `~/fx2-work/r4/provenance.py`. The round-3 clip folders have no run.txt for Runs 2 and
Runs 3 clips (harness/r3/runs2/save.sh did not write one; fixed in round 4). Existing clip folders are not changed,
so this table ties each clip back to its run instead.

Sources: `~/fx2-work/r3review/results.jsonl` (clip review), line 1 of each run's con.log (binary path and the
plugin's `mcsim=` ES), each run's verify.txt (md5), the clip's C0001.MP4 (md5 re-computed now) and the queue
scripts in `~/fx2-work/r3/` (`harness/r3/`).

Check column: yes = saved C0001.MP4 md5 = results.jsonl md5 = verify.txt md5, con.log binary = results.jsonl
binary, and con.log `mcsim=` = the ES the header check used (results.jsonl). 27 of 27 rows are yes.

All ES paths are under `~/fx2-work/`. Every ES listed regenerates byte-identically with the current
`tools/mcsim_es.py` (log: `~/fx2-work/r4/es_md5_check.log`).

Queue line: some runs were queued more than once (queue.sh, then queue3.sh or queue4.sh after a fix). The line
shown is in the script whose queue log names the run last, and whose ES matches the con.log `mcsim=` ES
[inference: the logs give times, not the command line].

Binary: `sony-fx2-qemu-cfx` = `~/sony-fx2-qemu-cfx/build/qemu-system-aarch64`; `sony-fx2-qemu-11.1.3` = main tree.

| clip folder (`clips/`) | C0001.MP4 md5 | run folder (`~/fx2-work/`) | binary tree | ES | ES md5 (12) | check | queue line |
|---|---|---|---|---|---|---|---|
| 2026-12-02-r3-fhd-25p-16m-420 | `b48848084af1555a466fc4e6e68b626a` | `r3s_pfh25_16` | sony-fx2-qemu-cfx | `r3/runs2/fhd420_l40.bin` | `6cc5f981ce33` | yes | `r3/runs2/queue4.sh:17` |
| 2026-12-02-r3-fb-cfx-mccomp13-w3-200 | `7cbf88648ad4768b3d3f62aa97cf6213` | `r3_fb_b` | sony-fx2-qemu-cfx | `es_match/h422_l51.bin` | `3da35cc0a143` | yes | `r3/queue1.sh:6` |
| 2026-12-02-r3-fb-cfx-mccomp0134-w3-120 | `7daae50f1e9d1dea4c5fc333a9456255` | `r3_fb_a` | sony-fx2-qemu-cfx | `es_match/h422_l51.bin` | `3da35cc0a143` | yes | `r3/queue1.sh:5` |
| 2026-12-02-r3-n2-ntsc-4k-5994p-200m-422 | `cd6ed5755f00b02b297306a7b50bc52d` | `r3_n2_4k60` | sony-fx2-qemu-cfx | `es_match/h422_l52.bin` | `c3c1157f8909` | yes | `r3/queue2.sh:12` |
| 2026-12-02-r3-ntsc-4k-2398p-100m-420 | `08a04b6e1bd4ca490db42e75d1d0ebf0` | `r3s_n4k24_100` | sony-fx2-qemu-cfx | `mcsim_es.bin` | `538120e349c4` | yes | `r3/runs2/queue3.sh:20` |
| 2026-12-02-r3-ntsc-4k-2997p-60m-420 | `bee784c3a34b1705046338f2d8f1e4e3` | `r3s_n4k30_60` | sony-fx2-qemu-cfx | `mcsim_es.bin` | `538120e349c4` | yes | `r3/runs2/queue3.sh:19` |
| 2026-12-02-r3-ntsc-4k-2398p-60m-420 | `a8f96651eef305c07c089a444633be9f` | `r3s_n4k24_60` | sony-fx2-qemu-cfx | `mcsim_es.bin` | `538120e349c4` | yes | `r3/runs2/queue3.sh:21` |
| 2026-12-02-r3-ntsc-fhd-11988p-60m-420 | `cfcbf0c5d66d2accce104511718e5e84` | `r3s_nfh120_60` | sony-fx2-qemu-cfx | `esfhd/mcsim_fhd.bin` | `71ca4de65860` | yes | `r3/runs2/queue3.sh:22` |
| 2026-12-02-r3-ntsc-4k-5994p-150m-420 | `a392566a785b4fc9eefeba9e958b1699` | `r3s_n4k60_150` | sony-fx2-qemu-cfx | `es_modes/h420_l52.bin` | `86a9be8632cb` | yes | `r3/runs2/queue4.sh:18` |
| 2026-12-02-r3-ntsc-fhd-2997p-16m-420 | `ec873d745ece22fe1de0d35006815335` | `r3s_nfh30_16` | sony-fx2-qemu-cfx | `r3/runs2/fhd420_l40.bin` | `6cc5f981ce33` | yes | `r3/runs2/queue4.sh:16` |
| 2026-12-02-r3-ntsc-fhd-2398p-50m-422 | `df0c8185947bc2a685e59fccdfcf4824` | `r3s_nfh24_422` | sony-fx2-qemu-cfx | `es_modes/fhd422_l41.bin` | `71f7232943e3` | yes | `r3/runs2/queue3.sh:26` |
| 2026-12-02-r3-ntsc-fhd-2997p-50m-422 | `48c67ce26ee71b9bc798f6a5551df54c` | `r3s_nfh30_422` | sony-fx2-qemu-cfx | `es_modes/fhd422_l41.bin` | `71f7232943e3` | yes | `r3/runs2/queue3.sh:24` |
| 2026-12-02-r3-ntsc-fhd-5994p-25m-420 | `c447176a9f0ab2764b7c989a7fc571af` | `r3s_nfh60_25` | sony-fx2-qemu-cfx | `es_modes/fhd420_l42.bin` | `8498df6a3e81` | yes | `r3/runs2/queue3.sh:23` |
| 2026-12-02-r3-ntsc-hs-4k-2398p-100m-420 | `09564484a919c32301d73934fed33ca2` | `r3s_nhs24_100` | sony-fx2-qemu-cfx | `r3/runs2/h420_l150.bin` | `b545aa50e8cb` | yes | `r3/runs2/queue3.sh:16` |
| 2026-12-02-r3-ntsc-hs-4k-2398p-30m-420 | `1d7ea4b29dd27bbfebc566fdac5071ef` | `r3s_nhs24_30` | sony-fx2-qemu-cfx | `r3/runs2/h420_l150.bin` | `b545aa50e8cb` | yes | `r3/runs2/queue3.sh:18` |
| 2026-12-02-r3-ntsc-hs-4k-2398p-50m-420 | `2aa757c662f40d2881d2795a743141d1` | `r3s_nhs24_50` | sony-fx2-qemu-cfx | `r3/runs2/h420_l150.bin` | `b545aa50e8cb` | yes | `r3/runs2/queue3.sh:17` |
| 2026-12-02-r3-ntsc-hs-4k-2398p-50m-422 | `08ef7bd38b5bf2727049bb6d4b7ca637` | `r3s_nhs24_50h` | sony-fx2-qemu-cfx | `es_modes/h422_l150.bin` | `edf7d340fad8` | yes | `r3/runs2/queue.sh:16` |
| 2026-12-02-r3-ntsc-hs-4k-5994p-45m-420 | `34a1eb2066e9829645d56116ae6cb25d` | `r3s_nhs60_45` | sony-fx2-qemu-cfx | `eshevc/h420.bin` | `bca677dc957f` | yes | `r3/runs2/queue.sh:13` |
| 2026-12-02-r3-ntsc-hs-4k-5994p-100m-422 | `16b69ae438ac2cc2140e8e002e0e2e7b` | `r3s_nhs60_100` | sony-fx2-qemu-cfx | `eshevc/h422.bin` | `b30b93400e52` | yes | `r3/runs2/queue.sh:11` |
| 2026-12-02-r3-ntsc-si-hd-2398p-89m-422 | `2b5eff5833e7f2dd1a9dec4a6a914500` | `r3s_nsihd24` | sony-fx2-qemu-cfx | `r2c/si_hd_l41.bin` | `116b85ddd970` | yes | `r3/runs2/queue4.sh:15` |
| 2026-12-02-r3-ntsc-hs-4k-5994p-75m-420 | `d90372a3525bc953e980958eabb48550` | `r3s_nhs60_75` | sony-fx2-qemu-cfx | `eshevc/h420.bin` | `bca677dc957f` | yes | `r3/runs2/queue.sh:12` |
| 2026-12-02-r3-ntsc-si-hd-2997p-111m-422 | `49e87c92d5df8cb68b9430dfa5cef503` | `r3s_nsihd30` | sony-fx2-qemu-cfx | `r2c/si_hd_l41.bin` | `116b85ddd970` | yes | `r3/runs2/queue4.sh:14` |
| 2026-12-02-r3-sd-ntsc-fhd-5994p-50m-422 | `fad159b2a0bb54bdc536c2a049d8931b` | `r3u_ns1_fh60` | sony-fx2-qemu-11.1.3 | `es_match/fhd422_l42.bin` | `503b78ba9e3f` | yes | `r3/runs3/queue2.sh:17 [inference: run queued 2 times; this is the script whose log names it last]` |
| 2026-12-02-r3-sd-pal-fhd-50p-50m-422 | `8ff6b49caa3e9d14ef83e4f088d90f30` | `r3u_c2_fh50` | sony-fx2-qemu-cfx | `es_match/fhd422_l42.bin` | `503b78ba9e3f` | yes | `r3/runs3/queue.sh:15` |
| 2026-12-02-r3-sd-pal-hs-4k-50p-150m-420 | `7dd68e552bb677ecc621bedbca8ae4cf` | `r3u_c2_hs420` | sony-fx2-qemu-cfx | `eshevc/h420.bin` | `bca677dc957f` | yes | `r3/runs3/queue.sh:17` |
| 2026-12-02-r3-tc-type0-duration-ntsc-4k-2997p-140m-422 | `1bbbedc561777ad607d271374bd001bc` | `r3u_tc0` | sony-fx2-qemu-cfx | `es_match/h422_l51.bin` | `3da35cc0a143` | yes | `r3/runs3/queue.sh:12` |
| 2026-12-02-r3-tc-type2-ubit-ntsc-4k-2997p-140m-422 | `3302f58705a65f66a4eaaea1105b0104` | `r3u_tc2` | sony-fx2-qemu-cfx | `es_match/h422_l51.bin` | `3da35cc0a143` | yes | `r3/runs3/queue.sh:13` |

Queue lines in full (variables such as `$R`, `$H4`, `$F` are set at the top of each queue script):

- `r3s_pfh25_16` (r3/runs2/queue4.sh:17): `run r3s_pfh25_16 env WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3s_pfh25_16 f3 "${F}DE.DE.E.UE.DE.DE." $Q/o_fhd420_l40.txt ",mcfps=25" $Q/fhd420_l40.bin`
- `r3_fb_b` (r3/queue1.sh:6): `w; echo "$(date +%T) r3_fb_b"; NOSINK=1 W3=200 r2/fb.sh r3_fb_b $CFX`
- `r3_fb_a` (r3/queue1.sh:5): `w; echo "$(date +%T) r3_fb_a"; NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh r3_fb_a $CFX`
- `r3_n2_4k60` (r3/queue2.sh:12): `SETTLE=3 W2=90 W3=150 MAX=800 ./m14/run.sh r3_n2_4k60 n2 "MLLUUUUURRE.E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=60000/1001" es_match/h422_l52.bin`
- `r3s_n4k24_100` (r3/runs2/queue3.sh:20): `run r3s_n4k24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_100 n2 "${F}E.DE.E.DE.DE.DE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin`
- `r3s_n4k30_60` (r3/runs2/queue3.sh:19): `run r3s_n4k30_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k30_60 n2 "${F}E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=30000/1001" mcsim_es.bin`
- `r3s_n4k24_60` (r3/runs2/queue3.sh:21): `run r3s_n4k24_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_60 n2 "${F}E.DE.E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin`
- `r3s_nfh120_60` (r3/runs2/queue3.sh:22): `run r3s_nfh120_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh120_60 n2 "${F}DE.DE.DE.DE." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin`
- `r3s_n4k60_150` (r3/runs2/queue4.sh:18): `run r3s_n4k60_150 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k60_150 n2 "${F}E.DE.E.UE.DE.DE." modes/o_h420_l52.txt ",mcfps=60000/1001" es_modes/h420_l52.bin`
- `r3s_nfh30_16` (r3/runs2/queue4.sh:16): `run r3s_nfh30_16 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_16 n2 "${F}DE.DE.E.UUE.DE.DE." $Q/o_fhd420_l40.txt ",mcfps=30000/1001" $Q/fhd420_l40.bin`
- `r3s_nfh24_422` (r3/runs2/queue3.sh:26): `run r3s_nfh24_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh24_422 n2 "${F}DE.DE.E.UE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=24000/1001" es_modes/fhd422_l41.bin`
- `r3s_nfh30_422` (r3/runs2/queue3.sh:24): `run r3s_nfh30_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_422 n2 "${F}DE.DE.E.UUE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=30000/1001" es_modes/fhd422_l41.bin`
- `r3s_nfh60_25` (r3/runs2/queue3.sh:23): `run r3s_nfh60_25 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh60_25 n2 "${F}DE.DE.E.UUUE.DE.DDE." modes/o_fhd420_l42.txt ",mcfps=60000/1001" es_modes/fhd420_l42.bin`
- `r3s_nhs24_100` (r3/runs2/queue3.sh:16): `run r3s_nhs24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_100 n2 "${F}U.E.E.DE.E.DE.DE.DE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc`
- `r3s_nhs24_30` (r3/runs2/queue3.sh:18): `run r3s_nhs24_30 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_30 n2 "${F}U.E.E.DE.E.DE.DE.DDDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc`
- `r3s_nhs24_50` (r3/runs2/queue3.sh:17): `run r3s_nhs24_50 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_50 n2 "${F}U.E.E.DE.E.DE.DE.DDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc`
- `r3s_nhs24_50h` (r3/runs2/queue.sh:16): `run r3s_nhs24_50h env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_50h n2 "${F}U.E.E.DE.E.DE.DE.DDE.E." modes/o_hs422_l150.txt ",mcfps=24000/1001" es_modes/h422_l150.bin hevc`
- `r3s_nhs60_45` (r3/runs2/queue.sh:13): `run r3s_nhs60_45 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_45 n2 "${F}U.E.E.DE.DE.DDDDE." modes/o_hs420.txt ",mcfps=60000/1001" eshevc/h420.bin hevc`
- `r3s_nhs60_100` (r3/runs2/queue.sh:11): `run r3s_nhs60_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_100 n2 "${F}U.E.E.DE.DE.DDE.E." modes/o_hs422.txt ",mcfps=60000/1001" eshevc/h422.bin hevc`
- `r3s_nsihd24` (r3/runs2/queue4.sh:15): `run r3s_nsihd24 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd24 n2 "${F}DDD.E.DE.E.DDE." r2c/o_si_hd_l41.txt ",mcfps=24000/1001" r2c/si_hd_l41.bin`
- `r3s_nhs60_75` (r3/runs2/queue.sh:12): `run r3s_nhs60_75 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_75 n2 "${F}U.E.E.DE.DE.DDDE." modes/o_hs420.txt ",mcfps=60000/1001" eshevc/h420.bin hevc`
- `r3s_nsihd30` (r3/runs2/queue4.sh:14): `run r3s_nsihd30 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd30 n2 "${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=30000/1001" r2c/si_hd_l41.bin`
- `r3u_ns1_fh60` (r3/runs3/queue2.sh:17 [inference: run queued 2 times; this is the script whose log names it last]): `$Q/run_w.sh r3u_ns1_fh60 ns1 ".${F}DE.DE.E.UUUE.DE.E." es_match/opts_fhd422_l42.txt ",mcfps=60000/1001" es_match/fhd422_l42.bin`
- `r3u_c2_fh50` (r3/runs3/queue.sh:15): `run r3u_c2_fh50 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3u_c2_fh50 c2 "${F}DE.DE.E.UUE.DE.E." es_match/opts_fhd422_l42.txt ",mcfps=50" es_match/fhd422_l42.bin`
- `r3u_c2_hs420` (r3/runs3/queue.sh:17): `run r3u_c2_hs420 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3u_c2_hs420 c2 "${F}U.E.E.DE.DE.DE." modes/o_hs420.txt ",mcfps=50" eshevc/h420.bin hevc`
- `r3u_tc0` (r3/runs3/queue.sh:12): `run r3u_tc0 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3u_tc0 n2 "${TC}UE.M." $H4 ",mcfps=30000/1001" $H4E`
- `r3u_tc2` (r3/runs3/queue.sh:13): `run r3u_tc2 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3u_tc2 n2 "${TC}DE.M." $H4 ",mcfps=30000/1001" $H4E`
