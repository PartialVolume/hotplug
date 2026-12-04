#!/usr/bin/env bash

# ==============================================================================
# Parallel Nwipe Manager with Hot-Plug Auto-Wipe
# ==============================================================================

# Configuration
WIPE_METHOD="dodshort"   # Options: zero, quick, dodshort, dod522022m, gutmann, random
VERIFY_MODE="last"       # Options: off, last, all
LOG_DIR="/tmp/nwipe_batch_$(date +%Y%m%d_%H%M%S)"
POLL_INTERVAL=3          # Seconds between status updates

# Colors for UI
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
NC='\033[0m'

# State tracking arrays
declare -A ACTIVE_PIDS       # [dev_path]=pid
declare -A DRIVE_STATUS      # [dev_path]="STARTING | INITIALISING PRNG | WIPING | COMPLETED | FAILED"
declare -A DRIVE_INFO        # [dev_path]="Model / Size"

# ==============================================================================
# Safety & Environment Checks
# ==============================================================================
if [[ $EUID -ne 0 ]]; then
   echo -e "${RED}Error: This script must be run as root (sudo).${NC}"
   exit 1
fi

for cmd in nwipe lsblk udevadm awk grep pgrep stdbuf; do
    if ! command -v "$cmd" &> /dev/null; then
        echo -e "${RED}Error: Required command '$cmd' not found.${NC}"
        exit 1
    fi
done

mkdir -p "$LOG_DIR"

cleanup() {
    echo -e "\n${YELLOW}Shutting down monitor...${NC}"
    exec 3<&- 2>/dev/null
    if [[ -n "$UDEV_PID" ]]; then
        kill "$UDEV_PID" 2>/dev/null
    fi
    echo -e "Logs preserved at: ${CYAN}$LOG_DIR${NC}"
    exit 0
}
trap cleanup SIGINT SIGTERM

get_root_disk() {
    local root_part
    root_part=$(findmnt -n -o SOURCE /)
    lsblk -no PKNAME "$root_part" 2>/dev/null | head -n1
}

start_wipe() {
    local dev="$1"
    local dev_name
    dev_name=$(basename "$dev")
    local log_file="$LOG_DIR/${dev_name}.log"

    # Refresh model/size on every start in case a swapped drive reuses a /dev/sdX letter
    local info
    info=$(lsblk -dno SIZE,MODEL,TRAN "$dev" 2>/dev/null | xargs)
    DRIVE_INFO["$dev"]="${info:-Unknown Drive}"

    # Unmount any partitions on target drive before wiping
    umount "${dev}"?* 2>/dev/null

    # Launch nwipe in nogui mode capturing stdout and stderr
    nwipe --nogui --autonuke \
          --method="$WIPE_METHOD" \
          --verify="$VERIFY_MODE" \
          "$dev" > "$log_file" 2>&1 &

    local pid=$!
    ACTIVE_PIDS["$dev"]=$pid
    DRIVE_STATUS["$dev"]="STARTING"
}

get_progress() {
    local dev="$1"
    local dev_name
    dev_name=$(basename "$dev")
    local log_file="$LOG_DIR/${dev_name}.log"

    if [[ ! -f "$log_file" ]]; then
        echo "Initializing log..."
        return
    fi

    # Match the SIGUSR1 progress line format
    local status_line
    status_line=$(grep -E "[0-9]+\.[0-9]+%" "$log_file" | tail -n 1)

    if [[ -z "$status_line" ]]; then
        # Fallback to the latest non-empty status line from nwipe
        status_line=$(grep -v '^[[:space:]]*$' "$log_file" | tail -n 1)
    fi

    if [[ -z "$status_line" ]]; then
        echo "Starting nwipe..."
    else
        echo "$status_line" | sed -E 's/^\[[0-9\/ :.-]+\][[:space:]]*(info:|notice:)?[[:space:]]*//'
    fi
}

# ==============================================================================
# Step 1: Initial Drive Discovery & Selection
# ==============================================================================
ROOT_DISK=$(get_root_disk)
echo -e "${CYAN}=== Available Block Devices ===${NC}"
echo -e "(OS Root Disk ${YELLOW}/dev/$ROOT_DISK${NC} is automatically excluded for safety)\n"

mapfile -t ALL_DISKS < <(lsblk -d -n -p -o NAME,SIZE,MODEL,TRAN | grep -v "loop" | grep -v "sr0")

SELECTABLE_DEVS=()
INDEX=1

for line in "${ALL_DISKS[@]}"; do
    dev=$(echo "$line" | awk '{print $1}')
    dev_base=$(basename "$dev")

    if [[ "$dev_base" == "$ROOT_DISK" ]]; then
        continue
    fi

    SELECTABLE_DEVS+=("$dev")
    info=$(echo "$line" | cut -d' ' -f2- | xargs)
    DRIVE_INFO["$dev"]="$info"
    printf "  ${GREEN}[%2d]${NC} %-15s %s\n" "$INDEX" "$dev" "$info"
    ((INDEX++))
done

if [[ ${#SELECTABLE_DEVS[@]} -eq 0 ]]; then
    echo -e "${YELLOW}No non-OS drives detected. Entering hot-plug wait mode...${NC}"
else
    echo -e "\nEnter the numbers of the drives to wipe (e.g., ${CYAN}1 2 4${NC}, ${CYAN}all${NC}, or ${CYAN}none${NC} to wait for hotplug):"
    read -r -p "> " selection

    if [[ "$selection" == "all" ]]; then
        for dev in "${SELECTABLE_DEVS[@]}"; do
            start_wipe "$dev"
        done
    elif [[ "$selection" != "none" && -n "$selection" ]]; then
        for num in $selection; do
            if [[ "$num" =~ ^[0-9]+$ ]] && (( num >= 1 && num <= ${#SELECTABLE_DEVS[@]} )); then
                target_dev="${SELECTABLE_DEVS[$((num-1))]}"
                start_wipe "$target_dev"
            fi
        done
    fi
fi

# ==============================================================================
# Step 2: Background Hot-Plug Monitor (udevadm on persistent FD 3)
# ==============================================================================
UDEV_FIFO="$LOG_DIR/udev_events.fifo"
UDEV_LOG="$LOG_DIR/udev_debug.log"
mkfifo "$UDEV_FIFO"

# Line-buffer udevadm output so events reach the FIFO immediately
stdbuf -oL udevadm monitor --kernel --subsystem-match=block > "$UDEV_FIFO" 2>/dev/null &
UDEV_PID=$!

# Open FIFO once read/write on FD 3 so loop reads never block on open()
exec 3<>"$UDEV_FIFO"

# ==============================================================================
# Step 3: Main Monitoring & Dashboard Loop
# ==============================================================================
while true; do
    # 1. Non-blocking read of udev hot-plug events from FD 3
    while read -r -t 0.1 -u 3 line; do
        echo "$line" >> "$UDEV_LOG"
        if [[ "$line" =~ KERNEL\[.*\]\ add[[:space:]]+.*\/block\/([a-zA-Z0-9]+)[[:space:]]+\(block\) ]]; then
            new_dev="/dev/${BASH_REMATCH[1]}"
            # Match whole disks (sda, sdd, nvme0n1) and ignore partitions (sdd1, nvme0n1p1)
            if [[ ! "$new_dev" =~ [0-9]$ || "$new_dev" =~ nvme[0-9]+n[0-9]+$ ]]; then
                sleep 1
                if [[ -b "$new_dev" && "$new_dev" != "/dev/$ROOT_DISK" ]]; then
                    cur_status="${DRIVE_STATUS[$new_dev]}"
                    if [[ "$cur_status" != "WIPING" && "$cur_status" != "STARTING" && "$cur_status" != "INITIALISING PRNG" ]]; then
                        start_wipe "$new_dev"
                    fi
                fi
            fi
        elif [[ "$line" =~ KERNEL\[.*\]\ remove[[:space:]]+.*\/block\/([a-zA-Z0-9]+)[[:space:]]+\(block\) ]]; then
            rem_dev="/dev/${BASH_REMATCH[1]}"
            if [[ "${DRIVE_STATUS[$rem_dev]}" == "COMPLETED" || "${DRIVE_STATUS[$rem_dev]}" == "FAILED"* ]]; then
                unset DRIVE_STATUS["$rem_dev"]
                unset DRIVE_INFO["$rem_dev"]
            fi
        fi
    done

    # 2. Check active processes & send SIGUSR1 only after PRNG init finishes
    for dev in "${!ACTIVE_PIDS[@]}"; do
        pid="${ACTIVE_PIDS[$dev]}"
        log_file="$LOG_DIR/$(basename "$dev").log"

        if kill -0 "$pid" 2>/dev/null; then
            # Gate SIGUSR1 until nwipe logs that wiping has started (past PRNG init)
            if [[ -f "$log_file" ]] && grep -qiE "(Invoking method|Starting round|Writing|Blanking|Verifying|Pass 1|round 1)" "$log_file"; then
                DRIVE_STATUS["$dev"]="WIPING"
                target_pid=$(pgrep -P "$pid" -x nwipe 2>/dev/null | head -n1)
                target_pid="${target_pid:-$pid}"
                kill -SIGUSR1 "$target_pid" 2>/dev/null
            else
                DRIVE_STATUS["$dev"]="INITIALISING PRNG"
            fi
        else
            wait "$pid" 2>/dev/null
            exit_code=$?
            unset ACTIVE_PIDS["$dev"]

            if [[ $exit_code -eq 0 ]]; then
                DRIVE_STATUS["$dev"]="COMPLETED"
            else
                last_err=$(tail -n 1 "$log_file" 2>/dev/null)
                DRIVE_STATUS["$dev"]="FAILED (Exit: $exit_code | $last_err)"
            fi
        fi
    done

    sleep 0.2

    # 3. Render Dashboard
    clear
    echo -e "${CYAN}================================================================================${NC}"
    echo -e "${CYAN}  PARALLEL NWIPE MANAGER  |  Method: ${YELLOW}$WIPE_METHOD${CYAN}  |  Hot-Plug Auto-Wipe: ${GREEN}ACTIVE${NC}"
    echo -e "${CYAN}================================================================================${NC}"
    echo -e "Logs: $LOG_DIR  |  Press ${YELLOW}Ctrl+C${NC} to exit monitor\n"

    echo -e "${BLUE}--- ACTIVE WIPES ---${NC}"
    active_count=0
    for dev in "${!DRIVE_STATUS[@]}"; do
        status="${DRIVE_STATUS[$dev]}"
        if [[ "$status" == "WIPING" || "$status" == "STARTING" || "$status" == "INITIALISING PRNG" ]]; then
            prog=$(get_progress "$dev")
            printf "  ${YELLOW}[%s]${NC} %-12s (%s)\n" "$status" "$dev" "${DRIVE_INFO[$dev]}"
            printf "           └─ %s\n" "$prog"
            ((active_count++))
        fi
    done
    if [[ $active_count -eq 0 ]]; then
        echo "  No drives currently wiping."
    fi

    echo ""

    echo -e "${GREEN}--- READY FOR REMOVAL (SWAP DRIVES NOW) ---${NC}"
    ready_count=0
    for dev in "${!DRIVE_STATUS[@]}"; do
        status="${DRIVE_STATUS[$dev]}"
        if [[ "$status" == "COMPLETED" || "$status" == FAILED* ]]; then
            if [[ "$status" == "COMPLETED" ]]; then
                badge="${GREEN}[DONE]  ${NC}"
            else
                badge="${RED}[ERROR] ${NC}"
            fi
            printf "  %b %-12s (%s) - %s\n" "$badge" "$dev" "${DRIVE_INFO[$dev]}" "$status"
            ((ready_count++))
        fi
    done
    if [[ $ready_count -eq 0 ]]; then
        echo "  No finished drives awaiting removal."
    fi

    echo -e "\n${CYAN}--------------------------------------------------------------------------------${NC}"
    echo -e "Insert any new hot-swap drive into an empty bay to automatically begin wiping."

    sleep "$POLL_INTERVAL"
done
