# Offline check of one completed --window session. Never drives gameplay.
# Usage: awk -f check_window.awk live.log
/^WINDOW fps=/ {
    summaries++
    for (i = 2; i <= NF; i++) {
        split($i, part, "=")
        if (part[2] ~ /^[0-9]+([.][0-9]+)?$/) stats[part[1]] = part[2] + 0
    }
}
END {
    n = split("frames shown completed failed dropped enqueue_us encode_us drawable_wait_us hud_us display_gpu_us encode_wait_p95_us fps", required)
    for (i = 1; i <= n; i++) {
        if (!(required[i] in stats)) {
            print "Missing window measurement", required[i]
            exit 2
        }
    }
    if (summaries != 1 || stats["shown"] < 1 || stats["failed"] || stats["dropped"] ||
        stats["completed"] != stats["frames"] || stats["display_gpu_us"] <= 0) {
        print "Need one visible run with valid GPU timestamps and no dropped or failed encodes"
        exit 2
    }
    cpu = stats["enqueue_us"] + stats["encode_us"] + stats["drawable_wait_us"] + stats["hud_us"]
    gpu = stats["display_gpu_us"]
    printf "%.2f FPS, %d/%d shown, average CPU %.3f ms, GPU %.3f ms, sum %.3f ms, CPU encode + wait p95 %.3f ms\n", \
        stats["fps"], stats["shown"], stats["frames"], cpu/1000, gpu/1000, (cpu+gpu)/1000, stats["encode_wait_p95_us"]/1000
    # Conservative mean work budget. CPU and GPU can overlap.
    exit (cpu + gpu >= 2000)
}
