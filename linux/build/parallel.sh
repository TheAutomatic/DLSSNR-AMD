# Sourced by the build scripts: their independent steps (compiler runs, shader sets) in parallel. par <command...> starts
# one in the background, at most NR_JOBS at a time (default: half the CPUs - a large unit takes 1-2 GB in the compiler);
# par_wait waits for every one and stops the build if any failed (set -e does not see a background step's status). What
# reads their output comes after par_wait; no step reads another's, so the outputs are those of one at a time. NR_JOBS
# is exported: a step that runs work of its own in parallel (build_network.py's glslang runs) shares the CPUs with it.
if [[ -z "${NR_JOBS:-}" ]]; then NR_JOBS=$(( $(nproc 2>/dev/null || echo 2) / 2 )); (( NR_JOBS > 0 )) || NR_JOBS=1; fi
export NR_JOBS
_par_pids=()
par() {
    while (( $(jobs -rp | wc -l) >= NR_JOBS )); do sleep 0.1; done
    "$@" &
    _par_pids+=($!)
}
par_wait() {
    local p rc=0
    for p in "${_par_pids[@]}"; do wait "$p" || rc=1; done
    _par_pids=()
    (( rc == 0 )) || { echo "a parallel build step failed (its messages above)" >&2; exit 1; }
}

# The three outer shader sets build alongside the network. Bound each set's compiler
# count even on a large host. Capture diagnostics per invocation, including stderr.
shader_jobs() {
    local jobs=$(( $(nproc 2>/dev/null || echo 1) / 4 ))
    (( jobs > 0 )) || jobs=1
    (( jobs <= NR_JOBS )) || jobs=$NR_JOBS
    NR_JOBS=${NR_SHADER_JOBS:-$jobs}
    [[ $NR_JOBS =~ ^[1-9][0-9]*$ ]] || { echo "invalid shader job count: $NR_JOBS" >&2; exit 1; }
}
compile_shader() {
    local message
    if ! message=$("$@" 2>&1); then
        printf '%s\n' "$message" >&2
        return 1
    fi
}
