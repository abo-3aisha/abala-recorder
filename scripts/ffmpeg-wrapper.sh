#!/usr/bin/env bash
# ffmpeg wrapper for Denial/Abala screen recording (Denial phone + Linux PC).
#
# screen-record pipes raw RGB0 frames to ffmpeg.  This wrapper turns that into
# the exact video codec/container/bitrate/framerate/rate-control choices made in
# Abala Recorder, captures PulseAudio device/mic sources independently with real
# gain + mic filters, and muxes everything cleanly on stop.
#
# Profile: $XDG_RUNTIME_DIR/abala-recorder-profile (key=value, user-controlled).

set -u

# Real ffmpeg/ffprobe/pactl binaries (never recurse into this wrapper).
FFMPEG_BIN="${ABLA_REAL_FFMPEG:-/usr/bin/ffmpeg}"
FFPROBE_BIN="${ABLA_REAL_FFPROBE:-/usr/bin/ffprobe}"
[ -x "$FFMPEG_BIN" ] || FFMPEG_BIN="$(command -v ffmpeg 2>/dev/null || echo /usr/bin/ffmpeg)"
[ -x "$FFPROBE_BIN" ] || FFPROBE_BIN="$(command -v ffprobe 2>/dev/null || echo /usr/bin/ffprobe)"
PACTL_BIN="$(command -v pactl 2>/dev/null || echo /usr/bin/pactl)"
IS_DENIAL=0
[ -x /usr/bin/screen-record.real ] && IS_DENIAL=1
[ "${ABLA_FORCE_PC:-0}" = "1" ] && IS_DENIAL=0
[ "${ABLA_FORCE_DENIAL:-0}" = "1" ] && IS_DENIAL=1

LOG="${XDG_STATE_HOME:-$HOME/.local/state}/screen-record-ffmpeg.log"
PROFILE="${XDG_RUNTIME_DIR:-/run/user/1000}/abala-recorder-profile"
mkdir -p "$(dirname "$LOG")" 2>/dev/null || true
printf '%s %s\n' "$(date '+%F %T')" "$*" >>"$LOG" 2>/dev/null || true

args=("$@")
n=${#args[@]}
is_capture=0
output=""
pipe_idx=-1
in_w=0
in_h=0

for ((i=0; i<n; i++)); do
    a="${args[$i]}"
    case "$a" in
        *.mp4|*.webm|*.mkv|*.avi|*.mov|*.ogv|*.wav|*.mp3|*.aac|*.flac|*.opus) output="$a" ;;
    esac
    [ "$a" = "rawvideo" ] && is_capture=1
    if [ "$a" = "-video_size" ] && [ $((i+1)) -lt "$n" ]; then
        in_w="${args[$((i+1))]%%x*}"
        in_h="${args[$((i+1))]##*x}"
        case "$in_w" in ''|*[!0-9]*) in_w=0 ;; esac
        case "$in_h" in ''|*[!0-9]*) in_h=0 ;; esac
    fi
    if [ "$a" = "pipe:0" ] && [ "$pipe_idx" -lt 0 ]; then
        pipe_idx=$i
    fi
done

# Defaults (legacy / Denial quick tile when no profile keys are present).
bitrate=8
encoder=hw
vcodec=h264
container=mp4
audio_source=none
device_source=""
mic_source=""
audio_format=aac
audio_kbps=160
device_gain_db=0
mic_gain_db=0
device_duck=0
mic_duck=0
rate_ctrl=vbr
crf=23
gop_sec=0
preset=ultrafast
threads=2
bframes=""
zerolatency=0
has_zerolatency=0
sample_rate=""
channels=2
mic_denoise=0
mic_comp=0
limiter=0
scale_w=""
scale_h=""
has_profile=0

if [ -f "$PROFILE" ]; then
    has_profile=1
    while IFS='=' read -r k v; do
        k="${k//[^a-z_]/}"
        case "$k" in
            bitrate|encoder|vcodec|container|audio_source|device_source|mic_source|\
            audio_format|audio_kbps|device_gain_db|mic_gain_db|device_duck|mic_duck|\
            rate_ctrl|crf|gop_sec|preset|threads|bframes|sample_rate|channels|\
            mic_denoise|mic_comp|limiter|scale_w|scale_h)
                printf -v "$k" '%s' "$v"
                ;;
            zerolatency)
                zerolatency="$v"
                has_zerolatency=1
                ;;
        esac
    done <"$PROFILE" 2>/dev/null || true
fi

case "$bitrate" in ''|*[!0-9]*) bitrate=8 ;; esac
if [ "$bitrate" -lt 2 ]; then bitrate=2; fi
if [ "$bitrate" -gt 100 ]; then bitrate=100; fi
case "$audio_kbps" in ''|*[!0-9]*) audio_kbps=160 ;; esac
if [ "$audio_kbps" -lt 32 ]; then audio_kbps=32; fi
if [ "$audio_kbps" -gt 512 ]; then audio_kbps=512; fi

clamp_int() {
    local v="${1:-0}" lo="$2" hi="$3" def="$4"
    if [[ ! "$v" =~ ^-?[0-9]+$ ]]; then v="$def"; fi
    if [ "$v" -lt "$lo" ]; then v="$lo"; fi
    if [ "$v" -gt "$hi" ]; then v="$hi"; fi
    echo "$v"
}
crf="$(clamp_int "$crf" 0 51 23)"
gop_sec="$(clamp_int "$gop_sec" 0 60 0)"
threads="$(clamp_int "$threads" 1 16 2)"
if [ -n "$bframes" ]; then bframes="$(clamp_int "$bframes" 0 4 0)"; fi

# Clamp dB gains to a safe, non-clipping range.
clamp_db() {
    local d="${1:-0}"
    if [[ ! "$d" =~ ^-?[0-9]+$ ]]; then echo 0; return; fi
    if [ "$d" -lt -18 ]; then d=-18; fi
    if [ "$d" -gt 12 ]; then d=12; fi
    echo "$d"
}
device_gain_db="$(clamp_db "$device_gain_db")"
mic_gain_db="$(clamp_db "$mic_gain_db")"

case "$rate_ctrl" in vbr|cbr|crf|lossless) ;; *) rate_ctrl=vbr ;; esac
case "$preset" in ultrafast|superfast|veryfast|faster|fast|medium|slow) ;; *) preset=ultrafast ;; esac
case "$sample_rate" in 44100|48000) ;; *) sample_rate="" ;; esac
case "$channels" in 1|2) ;; *) channels=2 ;; esac
case "$zerolatency" in 1|true|yes|on) zerolatency=1 ;; *) zerolatency=0 ;; esac
case "$mic_denoise" in 1) mic_denoise=1 ;; *) mic_denoise=0 ;; esac
case "$mic_comp" in 1) mic_comp=1 ;; *) mic_comp=0 ;; esac
case "$limiter" in 1) limiter=1 ;; *) limiter=0 ;; esac
case "$scale_w" in ''|*[!0-9]*) scale_w="" ;; esac
case "$scale_h" in ''|*[!0-9]*) scale_h="" ;; esac
if [ -n "$scale_w" ] && [ "$scale_w" -lt 64 ]; then scale_w=""; fi
if [ -n "$scale_h" ] && [ "$scale_h" -lt 64 ]; then scale_h=""; fi
scale_max=1920; [ "$IS_DENIAL" -eq 0 ] && scale_max=7680
if [ -n "$scale_w" ] && [ "$scale_w" -gt "$scale_max" ]; then scale_w=$scale_max; fi
if [ -n "$scale_h" ] && [ "$scale_h" -gt "$scale_max" ]; then scale_h=$scale_max; fi
if [ -n "$scale_w" ] && [ -n "$scale_h" ]; then
    scale_w=$(( scale_w / 2 * 2 ))
    scale_h=$(( scale_h / 2 * 2 ))
fi

patched=()
if [ "$is_capture" -eq 1 ] && [ -n "$output" ] && [ "$pipe_idx" -ge 0 ]; then
    # Input side (rawvideo + pipe:0) exactly as screen-record prepared it.
    for ((i=0; i<=pipe_idx; i++)); do
        patched+=("${args[$i]}")
    done

    input_fps="${args[$((pipe_idx-2))]:-30}"
    case "$input_fps" in ''|*[!0-9]*) input_fps=30 ;; esac
    if [ "$input_fps" -lt 1 ] || [ "$input_fps" -gt 240 ]; then input_fps=30; fi

    # Custom output size if requested, else downscale full-panel captures.
    scale_prefix=""
    if [ -n "$scale_w" ] && [ -n "$scale_h" ]; then
        scale_prefix="scale=${scale_w}:${scale_h}:flags=fast_bilinear,"
    elif [ "$in_w" -ge 1080 ] && { [ "$IS_DENIAL" -eq 1 ] || [ "$in_h" -gt "$in_w" ]; }; then
        scale_prefix="scale=486:1080:flags=fast_bilinear,"
    fi

    # Venus HW only handles H.264 MP4/MOV <=60 fps with VBR/CBR rate control.
    use_hw=0
    if [ "$encoder" = "hw" ] && [ "$vcodec" = "h264" ] && [ "$IS_DENIAL" -eq 1 ]; then
        case "$container" in
            mp4|mov)
                case "$rate_ctrl" in vbr|cbr) use_hw=1 ;; esac
                ;;
        esac
    fi
    if [ "$input_fps" -gt 60 ]; then
        use_hw=0
    fi
    case "$output" in
        *.mp4|*.mov) ;;
        *) use_hw=0 ;;
    esac
    case "$container" in
        webm)
            case "$vcodec" in vp9|av1) ;; *) vcodec=vp9 ;; esac
            use_hw=0
            ;;
        mov)
            case "$vcodec" in h264|hevc) ;; *) vcodec=h264 ;; esac
            ;;
        avi)
            case "$vcodec" in h264|vp9|av1) ;; *) vcodec=h264 ;; esac
            use_hw=0
            ;;
        mp4|mkv)
            case "$vcodec" in h264|hevc|vp9|av1) ;; *) vcodec=h264 ;; esac
            ;;
        *) container=mp4 ;;
    esac
    case "$container" in
        webm)
            case "$audio_format" in opus) ;; *) audio_format=opus ;; esac
            ;;
        mov)
            case "$audio_format" in aac|mp3|wav) ;; *) audio_format=aac ;; esac
            ;;
        avi)
            case "$audio_format" in aac|mp3|wav|flac) ;; *) audio_format=aac ;; esac
            ;;
        mp4|mkv)
            case "$audio_format" in aac|mp3|wav|opus|flac) ;; *) audio_format=aac ;; esac
            ;;
    esac

    # GOP / keyframe interval in frames.
    gop_n=15
    keyint_n=15
    if [ "$gop_sec" -gt 0 ]; then
        gop_n=$(( input_fps * gop_sec ))
        keyint_n=$input_fps
    fi

    # Rate-control args per codec.
    rc_args=()
    x265_loss=""
    case "$rate_ctrl" in
        vbr)
            rc_args=(-b:v "${bitrate}M")
            ;;
        cbr)
            rc_args=(-b:v "${bitrate}M" -minrate "${bitrate}M" -maxrate "${bitrate}M")
            if [ "$vcodec" = "h264" ] || [ "$vcodec" = "hevc" ]; then
                rc_args+=(-bufsize "$((bitrate*2))M")
            fi
            ;;
        crf)
            case "$vcodec" in
                h264|hevc) rc_args=(-crf "$crf") ;;
                vp9)       rc_args=(-crf "$crf" -b:v 0) ;;
                av1)       rc_args=(-crf "$crf" -b:v "${bitrate}M") ;;
            esac
            ;;
        lossless)
            case "$vcodec" in
                h264) rc_args=(-qp 0) ;;
                hevc) rc_args=(); x265_loss=":lossless=1" ;;
                vp9)  rc_args=(-lossless 1 -b:v 0) ;;
                av1)  rc_args=(-crf 0 -b:v "${bitrate}M") ;;
            esac
            ;;
    esac

    # Preset -> libvpx / libaom cpu-used mapping (0..8 valid in realtime).
    vp9_cpu=8
    av1_cpu=8
    case "$preset" in
        ultrafast|superfast) vp9_cpu=8; av1_cpu=8 ;;
        veryfast)            vp9_cpu=7; av1_cpu=8 ;;
        faster)              vp9_cpu=6; av1_cpu=7 ;;
        fast)                vp9_cpu=5; av1_cpu=7 ;;
        medium)              vp9_cpu=4; av1_cpu=6 ;;
        slow)                vp9_cpu=3; av1_cpu=4 ;;
    esac

    bf_args=()
    if [ -n "$bframes" ]; then bf_args=(-bf "$bframes"); fi

    case "$vcodec" in
        hevc)
            vfilter="${scale_prefix}format=yuv420p"
            tune_args=()
            if [ "$has_zerolatency" -eq 0 ] || [ "$zerolatency" = "1" ]; then
                tune_args=(-tune zerolatency)
            fi
            x265p="log-level=error:scenecut=0${x265_loss}"
            video_args=(-c:v libx265 -preset "$preset" "${tune_args[@]}"
                        -x265-params "$x265p" -threads "$threads" -pix_fmt yuv420p
                        -g "$gop_n" "${bf_args[@]}" "${rc_args[@]}")
            ;;
        vp9)
            vfilter="${scale_prefix}format=yuv420p"
            video_args=(-c:v libvpx-vp9 -deadline realtime -cpu-used "$vp9_cpu" -row-mt 1
                        -threads "$threads" -pix_fmt yuv420p -g "$gop_n" "${rc_args[@]}")
            ;;
        av1)
            vfilter="${scale_prefix}format=yuv420p"
            video_args=(-c:v libaom-av1 -cpu-used "$av1_cpu" -row-mt 1
                        -threads "$threads" -pix_fmt yuv420p -g "$gop_n" "${rc_args[@]}")
            ;;
        *)
            if [ "$use_hw" -eq 1 ]; then
                vfilter="${scale_prefix}format=nv12"
                video_args=(-c:v h264_v4l2m2m -pix_fmt nv12 -g "$gop_n" -b:v "${bitrate}M")
            else
                vfilter="${scale_prefix}format=yuv420p"
                tune_args=()
                if [ "$zerolatency" = "1" ]; then tune_args=(-tune zerolatency); fi
                video_args=(-c:v libx264 -preset "$preset" "${tune_args[@]}" -threads "$threads"
                            -pix_fmt yuv420p -g "$gop_n" -keyint_min "$keyint_n" -sc_threshold 0
                            "${bf_args[@]}" "${rc_args[@]}")
            fi
            ;;
    esac

    # Video and audio are captured by SEPARATE ffmpeg processes so a stalled or
    # broken Pulse source (e.g. suspended mic) can never starve video muxing or
    # prevent moov/trailer finalization.
    audio_args=()
    case "$audio_format" in
        wav)
            sr="${sample_rate:-44100}"
            audio_args=(-ar "$sr" -ac "$channels" -c:a pcm_s16le) ;;
        flac)
            sr="${sample_rate:-44100}"
            audio_args=(-ar "$sr" -ac "$channels" -sample_fmt s16 -c:a flac) ;;
        mp3)
            sr="${sample_rate:-44100}"
            audio_args=(-ar "$sr" -ac "$channels" -c:a libmp3lame -b:a "${audio_kbps}k") ;;
        opus)
            audio_args=(-ar 48000 -ac "$channels" -c:a libopus -b:a "${audio_kbps}k") ;;
        vorbis)
            audio_args=(-ar 48000 -ac "$channels" -c:a libvorbis -b:a "${audio_kbps}k") ;;
        *)
            sr="${sample_rate:-44100}"
            audio_args=(-ar "$sr" -ac "$channels" -c:a aac -b:a "${audio_kbps}k") ;;
    esac

    case "$output" in
        *.mp4)  vext=mp4 ;;
        *.mov)  vext=mov ;;
        *.mkv)  vext=mkv ;;
        *.webm) vext=webm ;;
        *.avi)  vext=avi ;;
        *)      vext=mkv ;;
    esac

    TMPD="$(mktemp -d /tmp/.abala-w-${$}-XXXXXX)"
    vtmp="$TMPD/v.$vext"
    vid_pid=""
    aud_pids=()

    finish_all() {
        trap - INT TERM
        if [ -n "$vid_pid" ] && kill -0 "$vid_pid" 2>/dev/null; then
            kill -INT "$vid_pid" 2>/dev/null || true
        fi
        for ap in "${aud_pids[@]:-}"; do
            [ -n "$ap" ] && kill -INT "$ap" 2>/dev/null || true
        done
    }
    cleanup_tmp() {
        [ -n "${TMPD:-}" ] && [ -d "$TMPD" ] && rm -rf "$TMPD"
    }
    trap finish_all INT TERM
    trap cleanup_tmp EXIT

    # Preserve screen-record's rawvideo pipe on fd 3 (background & jobs default
    # to /dev/null on fd 0 unless explicitly redirected).
    exec 3<&0

    vargs=("$FFMPEG_BIN" "${args[@]:0:$((pipe_idx+1))}")
    has_nostdin=0
    for a in "${args[@]:0:$((pipe_idx+1))}"; do
        [ "$a" = "-nostdin" ] && has_nostdin=1
    done
    [ "$has_nostdin" -eq 0 ] && vargs+=(-nostdin)
    vargs+=(-filter_complex "[0:v]${vfilter}[vout]" -map "[vout]" -an
            "${video_args[@]}" -fps_mode passthrough)
    case "$vtmp" in
        *.mp4|*.mov) vargs+=(-movflags +faststart) ;;
    esac
    vargs+=(-y "$vtmp")
    printf '%s video-only: %s\n' "$(date '+%F %T')" "${vargs[*]}" >>"$LOG" 2>/dev/null || true
    printf '%s\n' "${vargs[*]}" >"$TMPD/cmds.txt"

    # Launch independent raw-PCM audio recorders (headerless -> SIGKILL-safe).
    want_dev=0
    want_mic=0
    want_silence=0
    if [ "$has_profile" -eq 0 ]; then
        want_silence=1
    elif [ "$audio_source" = "device" ]; then
        want_dev=1
    elif [ "$audio_source" = "mic" ]; then
        want_mic=1
    elif [ "$audio_source" = "both" ]; then
        want_dev=1
        want_mic=1
    fi

    dev_pcm="$TMPD/dev.pcm"
    mic_pcm="$TMPD/mic.pcm"

    if [ "$want_dev" -eq 1 ]; then
        src="$device_source"
        if [ "$IS_DENIAL" -eq 1 ]; then
            [ -n "$src" ] || src="alsa_output.platform-sound.HiFi__Speaker__sink.monitor"
        else
            case "$src" in
                ""|alsa_output.platform-sound.*)
                    ds="$("$PACTL_BIN" get-default-sink 2>/dev/null || true)"
                    if [ -n "$ds" ]; then src="${ds}.monitor"; else src="default"; fi ;;
            esac
        fi
        if [ "$src" != "default" ]; then
            case "$src" in *.monitor) ;; *) src="${src}.monitor" ;; esac
        fi
        dcmd=("$FFMPEG_BIN" -hide_banner -loglevel error -nostdin
            -f pulse -i "$src" -af "volume=${device_gain_db}dB" -ar 48000 -ac 2 -c:a pcm_s16le
            -flush_packets 1 -f s16le -y "$dev_pcm")
        printf '%s audio-capture: %s\n' "$(date '+%F %T')" "${dcmd[*]}" >>"$LOG" 2>/dev/null || true
        printf '%s\n' "${dcmd[*]}" >>"$TMPD/cmds.txt"
        ( trap - INT TERM; exec "${dcmd[@]}" ) </dev/null 3<&- >/dev/null 2>&1 &
        aud_pids+=("$!")
    fi
    if [ "$want_mic" -eq 1 ]; then
        src="$mic_source"
        if [ "$IS_DENIAL" -eq 1 ]; then
            [ -n "$src" ] || src="alsa_input.platform-sound.HiFi__Mic__source"
        else
            case "$src" in ""|alsa_input.platform-sound.*) src="default" ;; esac
        fi
        mic_af="volume=${mic_gain_db}dB"
        [ "$mic_denoise" = "1" ] && mic_af="${mic_af},afftdn=nr=12"
        [ "$mic_comp" = "1" ] && mic_af="${mic_af},acompressor=threshold=-18dB:ratio=3:attack=15:release=200:makeup=2"
        mcmd=("$FFMPEG_BIN" -hide_banner -loglevel error -nostdin
            -f pulse -i "$src" -af "$mic_af" -ar 48000 -ac 2 -c:a pcm_s16le
            -flush_packets 1 -f s16le -y "$mic_pcm")
        printf '%s audio-capture: %s\n' "$(date '+%F %T')" "${mcmd[*]}" >>"$LOG" 2>/dev/null || true
        printf '%s\n' "${mcmd[*]}" >>"$TMPD/cmds.txt"
        ( trap - INT TERM; exec "${mcmd[@]}" ) </dev/null 3<&- >/dev/null 2>&1 &
        aud_pids+=("$!")
    fi

    # Keep fd 0 connected to screen-record's rawvideo pipe via explicit <&3.
    "${vargs[@]}" <&3 &
    vid_pid=$!
    while true; do
        wait "$vid_pid"
        vrc=$?
        if kill -0 "$vid_pid" 2>/dev/null; then
            continue
        fi
        break
    done
    vid_pid=""
    exec 3<&-
    trap - INT TERM

    # Stop audio recorders gracefully with a hard 1.2s deadline, then SIGKILL.
    if [ "${#aud_pids[@]}" -gt 0 ]; then
        for ap in "${aud_pids[@]}"; do
            [ -n "$ap" ] && kill -INT "$ap" 2>/dev/null || true
        done
        deadline=$(( $(date +%s%N) + 1200000000 ))
        any_live=1
        while [ "$any_live" -eq 1 ]; do
            any_live=0
            for ap in "${aud_pids[@]}"; do
                if [ -n "$ap" ] && kill -0 "$ap" 2>/dev/null; then
                    st=$(ps -o stat= -p "$ap" 2>/dev/null || true)
                    case "$st" in Z*|'') ;; *) any_live=1 ;; esac
                fi
            done
            [ "$any_live" -eq 1 ] || break
            if [ "$(date +%s%N)" -ge "$deadline" ]; then
                for ap in "${aud_pids[@]}"; do
                    [ -n "$ap" ] && kill -9 "$ap" 2>/dev/null || true
                done
                break
            fi
            sleep 0.05
        done
        for ap in "${aud_pids[@]}"; do
            [ -n "$ap" ] && wait "$ap" 2>/dev/null || true
        done
    fi

    # Verify video encoded successfully (has real video stream) before muxing.
    vstreams=$("$FFPROBE_BIN" -v error -select_streams v:0 -show_entries stream=index \
               -of csv=p=0 "$vtmp" 2>/dev/null || true)
    if [ -z "$vstreams" ]; then
        printf '%s video tmp missing/no video stream (vrc=%s)\n' "$(date '+%F %T')" "$vrc" >>"$LOG" 2>/dev/null || true
        cp "$TMPD/cmds.txt" "/tmp/.abala-last-cmds.$$" 2>/dev/null && mv -f "/tmp/.abala-last-cmds.$$" /tmp/.abala-last-cmds 2>/dev/null || true
        exit 1
    fi

    vdur=$("$FFPROBE_BIN" -v error -show_entries format=duration \
           -of csv=p=0 "$vtmp" 2>/dev/null || true)
    case "$vdur" in
        ''|0|0.*) vdur="" ;;
        *[!0-9.]*) vdur="" ;;
    esac

    # Audio is usable only if it contains real samples (> 25ms of 48k stereo s16).
    dev_ok=0
    mic_ok=0
    [ "$want_dev" -eq 1 ] && [ -f "$dev_pcm" ] && [ "$(stat -c %s "$dev_pcm" 2>/dev/null || echo 0)" -gt 9600 ] && dev_ok=1
    [ "$want_mic" -eq 1 ] && [ -f "$mic_pcm" ] && [ "$(stat -c %s "$mic_pcm" 2>/dev/null || echo 0)" -gt 9600 ] && mic_ok=1

    mux=("$FFMPEG_BIN" -hide_banner -loglevel warning -nostdin -i "$vtmp")
    mux_map=(-map 0:v:0 -c:v copy)

    if [ "$has_profile" -eq 1 ] && [ "$want_dev" -eq 0 ] && [ "$want_mic" -eq 0 ]; then
        mux+=("${mux_map[@]}" -an)
    elif [ "$want_silence" -eq 1 ]; then
        mux+=(-f lavfi -i anullsrc=r=48000:cl=stereo "${mux_map[@]}" -map 1:a:0 "${audio_args[@]}")
        [ -n "$vdur" ] && mux+=(-t "$vdur") || mux+=(-shortest)
    else
        # Build extra inputs AFTER the video input ($vtmp is input 0).
        extra_inputs=()
        filt=""
        if [ "$dev_ok" -eq 1 ] && [ "$mic_ok" -eq 1 ]; then
            extra_inputs+=(-f s16le -channel_layout stereo -ar 48000 -ac 2 -i "$dev_pcm"
                           -f s16le -channel_layout stereo -ar 48000 -ac 2 -i "$mic_pcm")
            filt="[1:a][2:a]amix=inputs=2:duration=longest:dropout_transition=0:normalize=0,apad[aout]"
            amap="[aout]"
        elif [ "$dev_ok" -eq 1 ]; then
            extra_inputs+=(-f s16le -channel_layout stereo -ar 48000 -ac 2 -i "$dev_pcm")
            filt="[1:a]apad[aout]"
            amap="[aout]"
        elif [ "$mic_ok" -eq 1 ]; then
            extra_inputs+=(-f s16le -channel_layout stereo -ar 48000 -ac 2 -i "$mic_pcm")
            filt="[1:a]apad[aout]"
            amap="[aout]"
        else
            extra_inputs+=(-f lavfi -i anullsrc=r=48000:cl=stereo)
            filt="[1:a]apad[aout]"
            amap="[aout]"
        fi
        if [ "$limiter" = "1" ]; then
            filt="${filt/\[aout\]/,alimiter=limit=0.95:level=false[aout]}"
        fi
        mux+=("${extra_inputs[@]}" -filter_complex "$filt" "${mux_map[@]}" -map "$amap" "${audio_args[@]}")
        [ -n "$vdur" ] && mux+=(-t "$vdur") || mux+=(-shortest)
    fi

    case "$output" in
        *.mp4|*.mov) mux+=(-movflags +faststart) ;;
    esac
    mux+=(-y "$output")
    printf '%s mux: %s\n' "$(date '+%F %T')" "${mux[*]}" >>"$LOG" 2>/dev/null || true
    printf '%s\n' "${mux[*]}" >>"$TMPD/cmds.txt"
    "${mux[@]}" </dev/null
    mrc=$?
    cp "$TMPD/cmds.txt" "/tmp/.abala-last-cmds.$$" 2>/dev/null && mv -f "/tmp/.abala-last-cmds.$$" /tmp/.abala-last-cmds 2>/dev/null || true
    exit "$mrc"
else
    i=0
    while [ "$i" -lt "$n" ]; do
        a="${args[$i]}"
        j=$((i + 1))
        if [ "$a" = "-c:v" ] && [ "$j" -lt "$n" ]; then
            b="${args[$j]}"
            case "$b" in
                h264|libx264)
                    patched+=("-c:v" "libx264")
                    i=$((i + 2))
                    continue
                    ;;
            esac
        fi
        patched+=("$a")
        i=$((i + 1))
    done
fi

printf '%s patched: %s\n' "$(date '+%F %T')" "${patched[*]}" >>"$LOG" 2>/dev/null || true

exec "$FFMPEG_BIN" "${patched[@]}"
