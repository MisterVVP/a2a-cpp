# C2048 user-space CPU samples

Each capture contains concurrent client and server samples from one independent regular GetTask run. The two batching-on captures bracket the sync control in execution order. Run outcomes appear in the [full rows](../rows.json).

| Run | Stacks | Target PIDs, arguments and affinity | Capture diagnostics |
|---|---|---|---|
| Async on, first | [Samples](r1-c2048-on/stacks.json.gz) | [Processes](r1-c2048-on/processes.json) | [perf output](r1-c2048-on/perf.log) |
| Sync | [Samples](r2-c2048-sync/stacks.json.gz) | [Processes](r2-c2048-sync/processes.json) | [perf output](r2-c2048-sync/perf.log) |
| Async on, second | [Samples](r3-c2048-on/stacks.json.gz) | [Processes](r3-c2048-on/processes.json) | [perf output](r3-c2048-on/perf.log) |

Four seconds after the wire client appeared, the following command collected eight seconds of samples from the attached processes and their threads.

```sh
perf record --no-buildid-cache --no-bpf-event --all-user --user-callchains \
  -e cpu-clock:u -F 149 --call-graph dwarf,8192 \
  -p "$server_pid,$client_pid" -o perf.data -- sleep 8
perf script -i perf.data -F pid,tid,event,ip,sym,dso
```

The gzip-compressed JSON exports retain every sampled stack as a count by process role and thread ID. Each entry in `samples_side_tid_stack_count` holds the role, thread ID, stack index and count. `stacks_leaf_first` indexes `frames_dso_symbol`, whose entries hold the library or executable name and the symbol. `[unknown]` preserves unresolved symbols. Summing counts by role gives the denominators used in the report. Matching library basenames beginning with `libgrpc.so`, `libgrpc++.so` or `libgpr.so` gives the gRPC library counts. Refill and batch-drain counts match frames whose symbols contain `Measurement::Start` or `DrainWork` respectively.
