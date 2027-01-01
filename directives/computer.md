# Local machine

Priority: Measure free RAM, disk, CPU and available devices before heavy work. Recheck capacity as the job runs.

Check current capacity with `free -h`, `df -h`, `nproc` and device-specific tools before a heavy job. Inspect mount points and the actual workspace. Never assume a GPU, free space or an old host profile. Keep private files, other sessions and rollback copies intact.
