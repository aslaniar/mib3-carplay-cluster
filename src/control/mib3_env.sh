#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# mib3_env.sh -- shared runtime discovery + shim-config writer (source with `.`).
# Busybox ash compatible; read-only discovery (/proc, RSI HTTP). Env overrides win.

mib3__warn() {
  _mib3_w="[mib3_env] $*"
  [ -n "${MIB3_ENV_LOG:-}" ] && printf '%s\n' "$_mib3_w" >>"$MIB3_ENV_LOG" 2>/dev/null
  printf '%s\n' "$_mib3_w" >&2
}

# ---- /proc TCP listeners + process discovery -------------------------------
mib3__pids_matching() {   # <extended-regex, case-insensitive> -> pids
  [ -d /proc ] || return 0
  for _mib3_d in /proc/[0-9]*; do
    [ -r "$_mib3_d/cmdline" ] || continue
    _mib3_c=$(tr '\0' ' ' <"$_mib3_d/cmdline" 2>/dev/null) || continue
    [ -n "$_mib3_c" ] || continue
    _mib3_base=${_mib3_c%% *}; _mib3_base=${_mib3_base##*/}
    if printf '%s\n' "$_mib3_base" | grep -E -i -q -- "$1" 2>/dev/null; then
      printf '%s\n' "${_mib3_d#/proc/}"; continue
    fi
    # Never match a JVM/shell by its arguments: java carries properties like
    # -Dde.vw.mib.displaymanagement.highprio that are not the service process.
    case "$_mib3_base" in
      java|python|python2|python3|sh|ash|bash|busybox) continue ;;
    esac
    printf '%s\n' "$_mib3_c" | grep -E -i -q -- "$1" 2>/dev/null \
      && printf '%s\n' "${_mib3_d#/proc/}"
  done
}

mib3__ports_of_pids() {   # <pids...> -> decimal listening TCP ports
  _mib3_inodes=""
  for _mib3_p in "$@"; do
    [ -d "/proc/$_mib3_p/fd" ] && _mib3_inodes="${_mib3_inodes}
$(ls -l "/proc/$_mib3_p/fd" 2>/dev/null | sed -n 's/.*socket:\[\([0-9][0-9]*\)\].*/\1/p')"
  done
  [ -n "$_mib3_inodes" ] || return 0
  for _mib3_f in /proc/net/tcp /proc/net/tcp6; do
    [ -r "$_mib3_f" ] || continue
    awk 'NR>1 && $4=="0A" { n=split($2,a,":"); if (n==2) print a[n], $10 }' "$_mib3_f" 2>/dev/null \
      | while read -r _mib3_hp _mib3_ino; do
          [ -n "$_mib3_hp" ] && [ -n "$_mib3_ino" ] || continue
          printf '%s\n' "$_mib3_inodes" | grep -qx "$_mib3_ino" 2>/dev/null \
            && printf '%d\n' "$((0x$_mib3_hp))"
        done
  done | sort -n | uniq
}

mib3_discover_rsi_port() {   # <service> <probe-path> <process-regex> -> port
  _mib3_probe_path=$2
  _mib3_pids=$(mib3__pids_matching "$3")
  [ -n "$_mib3_pids" ] || { mib3__warn "$1: no process matching /$3/ under /proc"; return 1; }
  # shellcheck disable=SC2086
  _mib3_ports=$(mib3__ports_of_pids $_mib3_pids)
  [ -n "$_mib3_ports" ] || { mib3__warn "$1: process(es) $_mib3_pids hold no listening TCP port"; return 1; }
  for _mib3_p in $_mib3_ports; do
    # A valid RSI reply is JSON even when its resource list is empty
    # ({"data":[],"status":"ok"}); --fail rejects 404/500 error pages.
    _mib3_resp=$(curl -fsS --max-time 2 "http://127.0.0.1:${_mib3_p}${_mib3_probe_path}" 2>/dev/null || true)
    case "$_mib3_resp" in *'"data"'*|*'"status"'*) printf '%s\n' "$_mib3_p"; return 0 ;; esac
  done
  mib3__warn "$1: candidate port(s) [$_mib3_ports] from pid(s) $_mib3_pids did not answer $_mib3_probe_path"
  return 1
}

mib3_dmp_port() {   # displaymanagement RSI
  [ -n "${MIB3_DLV_DMP:-}" ] && { printf '%s\n' "$MIB3_DLV_DMP"; return 0; }
  mib3_discover_rsi_port displaymanagement /displaymanagement/displays \
    'mcu[-_]?interpreter|display[-_]?management|display[-_]?manager|display[-_]?mgmt|mcu[-_]?display'
}

mib3_mrp_port() {   # maprenderer RSI
  [ -n "${MIB3_DLV_MRP:-}" ] && { printf '%s\n' "$MIB3_DLV_MRP"; return 0; }
  [ -n "${MIB3_MR_PORT:-}" ] && { printf '%s\n' "$MIB3_MR_PORT"; return 0; }
  mib3_discover_rsi_port maprenderer /maprenderer/renderers \
    'map[-_]?renderer|tsd\.nav\.mainapp|navi[-_]?engine|navi\.mainapp'
}

# ---- multi-screen-server process discovery ---------------------------------
mib3_mss_pids() {
  [ -n "${PATHB_MSS_PID:-}" ] && { printf '%s\n' "$PATHB_MSS_PID"; return 0; }
  [ -n "${MIB3_MSS_PID:-}" ] && { printf '%s\n' "$MIB3_MSS_PID"; return 0; }
  _mib3_name="${MIB3_DLV_MSS_NAME:-${MIB3_MSS_NAME:-${PATHB_MSS_NAME:-}}}"
  if [ -n "$_mib3_name" ]; then mib3__pids_matching "$_mib3_name"; return 0; fi
  mib3__pids_matching 'multi[-_]screen([-_]server)?'
}

mib3_mss_name() {
  _mib3_name="${MIB3_DLV_MSS_NAME:-${MIB3_MSS_NAME:-${PATHB_MSS_NAME:-}}}"
  [ -n "$_mib3_name" ] && { printf '%s\n' "$_mib3_name"; return 0; }
  _mib3_p=$(mib3_mss_pids | head -n 1)
  [ -n "${_mib3_p:-}" ] || return 1
  _mib3_argv=$(tr '\0' '\n' <"/proc/$_mib3_p/cmdline" 2>/dev/null | head -n 1)
  _mib3_base=${_mib3_argv##*/}
  [ -n "$_mib3_base" ] || _mib3_base=$(cat "/proc/$_mib3_p/comm" 2>/dev/null)
  [ -n "$_mib3_base" ] && printf '%s\n' "$_mib3_base"
}

# ---- cluster transport: RSI streamParameters + IPv6 route interface --------
mib3_stream_transport() {   # sets MIB3_TR_GROUP / MIB3_TR_PORT
  _mib3_dmp=$(mib3_dmp_port) || return 1
  _mib3_json=$(curl -sS --max-time 2 \
    "http://${MIB3_DLV_RSI:-127.0.0.1}:${_mib3_dmp}/displaymanagement/streamParameters" 2>/dev/null || true)
  [ -n "$_mib3_json" ] || return 1
  _mib3_gp=$(printf '%s' "$_mib3_json" | awk '
  { n=split($0,parts,"},"); first=""
    for (i=1;i<=n;i++) { p=parts[i]; ip=""; port=""
      if (match(p,/"ip"[[:space:]]*:[[:space:]]*"[^"]*"/)) { s=substr(p,RSTART,RLENGTH); sub(/^[^:]*:[[:space:]]*"/,"",s); sub(/"$/,"",s); ip=s }
      if (match(p,/"port"[[:space:]]*:[[:space:]]*[0-9]+/)) { s=substr(p,RSTART,RLENGTH); sub(/.*:/,"",s); gsub(/[^0-9]/,"",s); port=s }
      if (ip==""||port=="") continue
      if (first=="") first=ip " " port
      if (p ~ /"name"[[:space:]]*:[[:space:]]*"navi-kombi-streamparameters"/) { print ip, port; exit }
    }
    if (first!="") print first }')
  [ -n "$_mib3_gp" ] || return 1
  MIB3_TR_GROUP=${_mib3_gp% *}; MIB3_TR_PORT=${_mib3_gp#* }
  case "$MIB3_TR_PORT" in ''|*[!0-9]*) return 1 ;; esac
}

mib3__iface_from_proc_route() {   # <group-ipv6> -> interface from /proc/net/ipv6_route
  [ -r /proc/net/ipv6_route ] || return 1
  awk -v want="$1" '
  function hx(c) { return index("0123456789abcdef", c) - 1 }
  function v6h(ip,  pa,l,r,nl,nr,la,ra,i,o,g) {
    ip=tolower(ip); gsub(/^\[/,"",ip); gsub(/\]$/,"",ip); o=""
    if (index(ip,"::")>0) {
      split(ip,pa,"::"); l=pa[1]; r=pa[2]
      nl=(l=="")?0:split(l,la,":"); nr=(r=="")?0:split(r,ra,":")
      for (i=1;i<=nl;i++) { g=la[i]; while (length(g)<4) g="0" g; o=o g }
      for (i=1;i<=8-nl-nr;i++) o=o "0000"
      for (i=1;i<=nr;i++) { g=ra[i]; while (length(g)<4) g="0" g; o=o g }
    } else { n=split(ip,pa,":")
      for (i=1;i<=n;i++) { g=pa[i]; while (length(g)<4) g="0" g; o=o g } }
    return o
  }
  function pmatch(d,f,pl,  c,rm,dh,fh,sh) {
    c=int(pl/4); rm=pl%4
    if (substr(d,1,c)!=substr(f,1,c)) return 0
    if (rm>0) { dh=hx(substr(d,c+1,1)); fh=hx(substr(f,c+1,1)); sh=4-rm
      if (int(dh/(2^sh))!=int(fh/(2^sh))) return 0 }
    return 1
  }
  BEGIN { full=v6h(want); b=-1; bi=""; bl=-1; bli="" }
  NF>=2 { iface=$NF; ph=tolower($2); if (length(ph)<2) next
    pl=hx(substr(ph,1,1))*16+hx(substr(ph,2,1))
    if (pmatch(tolower($1),full,pl)) {
      if (iface!="lo" && pl>b) { b=pl; bi=iface }
      if (pl>bl) { bl=pl; bli=iface } } }
  END { if (bi!="") print bi; else if (bli!="") print bli }' /proc/net/ipv6_route 2>/dev/null
}

mib3_iface_for_group() {   # <group-ipv6> -> egress interface name
  if command -v ip >/dev/null 2>&1; then
    _mib3_if=$(ip -6 route get "$1" 2>/dev/null | awk '{for(i=1;i<NF;i++) if($i=="dev"){print $(i+1); exit}}')
    [ -n "$_mib3_if" ] && { printf '%s\n' "$_mib3_if"; return 0; }
  fi
  _mib3_if=$(mib3__iface_from_proc_route "$1")
  [ -n "$_mib3_if" ] && { printf '%s\n' "$_mib3_if"; return 0; }
  return 1
}

mib3_resolve_transport() {   # sets MIB3_TR_DST / MIB3_TR_PORT; PATHB_* overrides win
  _mib3_env_dst="${PATHB_DST:-}"; _mib3_env_port="${PATHB_GROUP_PORT:-}"
  _mib3_group=""; _mib3_port=""
  if [ -z "$_mib3_env_dst" ] || [ -z "$_mib3_env_port" ]; then
    mib3_stream_transport && { _mib3_group=$MIB3_TR_GROUP; _mib3_port=$MIB3_TR_PORT; }
  fi
  if [ -n "$_mib3_env_dst" ]; then MIB3_TR_DST=$_mib3_env_dst; else
    if [ -z "$_mib3_group" ]; then
      _mib3_group="ff14::2:4"
      mib3__warn "transport: streamParameters discovery failed; using legacy group ff14::2:4"
    fi
    case "$_mib3_group" in *%*) MIB3_TR_DST=$_mib3_group ;; *)
      _mib3_if=$(mib3_iface_for_group "$_mib3_group") || _mib3_if=""
      if [ -z "$_mib3_if" ]; then
        _mib3_if="eth0.5"
        mib3__warn "transport: no IPv6 route/interface for group $_mib3_group; falling back to interface eth0.5"
      fi
      MIB3_TR_DST="${_mib3_group}%${_mib3_if}" ;;
    esac
  fi
  if [ -n "$_mib3_env_port" ]; then MIB3_TR_PORT=$_mib3_env_port
  elif [ -n "$_mib3_port" ]; then MIB3_TR_PORT=$_mib3_port
  else MIB3_TR_PORT=42800; mib3__warn "transport: streamParameters discovery failed; using legacy port 42800"; fi
}

# ---- shared shim config / cluster geometry / view areas --------------------
mib3_norm_enabled() { case "${1:-}" in off) echo off ;; *) echo on ;; esac; }
mib3_norm_eta()     { case "${1:-}" in on)  echo on  ;; *) echo off ;; esac; }
mib3_norm_mode() {
  case "${1:-}" in minimal) echo center ;; full) echo left ;;
    center|left|right|off) echo "${1:-}" ;; *) echo off ;; esac
}
mib3_mode_vi() { case "$(mib3_norm_mode "${1:-}")" in center) echo 1;; left) echo 3;; right) echo 5;; *) echo 2;; esac; }
mib3_mode_url() {
  _mib3_m=$(mib3_norm_mode "${1:-}"); _mib3_e=$(mib3_norm_eta "${2:-}")
  [ "$_mib3_e" = on ] && _mib3_q=yes || _mib3_q=no
  case "$_mib3_m" in
    center) echo "maps:/car/instrumentcluster?showETA=${_mib3_q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
    left)   echo "maps:/car/instrumentcluster?showETA=${_mib3_q}&maneuverLayout=leftAligned&showSpeedLimit=no" ;;
    right)  echo "maps:/car/instrumentcluster?showETA=${_mib3_q}&maneuverLayout=rightAligned&showSpeedLimit=no" ;;
    *)      echo "maps:/car/instrumentcluster/map?showETA=${_mib3_q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
  esac
}

mib3_read_state() {   # sets normalized MIB3_STATE_{ENABLED,MODE,ETA}
  _mib3_en=""; _mib3_md=""; _mib3_et=""
  for _mib3_d in /dev/shm /data/mib3carplay/state; do
    [ -z "$_mib3_en" ] && [ -s "$_mib3_d/carplay_enabled" ] && _mib3_en=$(tr -d ' \r\n' <"$_mib3_d/carplay_enabled" 2>/dev/null)
    [ -z "$_mib3_en" ] && [ -s "$_mib3_d/enabled" ]         && _mib3_en=$(tr -d ' \r\n' <"$_mib3_d/enabled" 2>/dev/null)
    [ -z "$_mib3_md" ] && [ -s "$_mib3_d/carplay_mode" ]    && _mib3_md=$(tr -d ' \r\n' <"$_mib3_d/carplay_mode" 2>/dev/null)
    [ -z "$_mib3_md" ] && [ -s "$_mib3_d/mode" ]            && _mib3_md=$(tr -d ' \r\n' <"$_mib3_d/mode" 2>/dev/null)
    [ -z "$_mib3_et" ] && [ -s "$_mib3_d/carplay_eta" ]     && _mib3_et=$(tr -d ' \r\n' <"$_mib3_d/carplay_eta" 2>/dev/null)
    [ -z "$_mib3_et" ] && [ -s "$_mib3_d/eta" ]             && _mib3_et=$(tr -d ' \r\n' <"$_mib3_d/eta" 2>/dev/null)
  done
  MIB3_STATE_ENABLED=$(mib3_norm_enabled "$_mib3_en")
  MIB3_STATE_MODE=$(mib3_norm_mode "$_mib3_md")
  MIB3_STATE_ETA=$(mib3_norm_eta "$_mib3_et")
}

mib3_cfg_dims() {   # sets MIB3_CFG_W / MIB3_CFG_H from existing cfg (1280x480 fallback)
  _mib3_cf="${MIB3_SHIM_CFG:-/dev/shm/mib3shim.cfg}"
  _mib3_w=$(sed -n 's/^MIB3_SHIM_W=//p' "$_mib3_cf" 2>/dev/null | head -n 1)
  _mib3_h=$(sed -n 's/^MIB3_SHIM_H=//p' "$_mib3_cf" 2>/dev/null | head -n 1)
  case "${_mib3_w:-}" in ''|*[!0-9]*) _mib3_w=1280 ;; esac
  case "${_mib3_h:-}" in ''|*[!0-9]*) _mib3_h=480 ;; esac
  MIB3_CFG_W=$_mib3_w; MIB3_CFG_H=$_mib3_h
}

mib3_detect_cluster_dims() {   # sets MIB3_CLUSTER_W / MIB3_CLUSTER_H
  MIB3_CLUSTER_W=1280; MIB3_CLUSTER_H=480
  _mib3_dmp=$(mib3_dmp_port) || return 0
  for _mib3_ep in renderingSurfaces displays; do
    _mib3_json=$(curl -sS --max-time 2 \
      "http://${MIB3_DLV_RSI:-127.0.0.1}:${_mib3_dmp}/displaymanagement/${_mib3_ep}" 2>/dev/null || true)
    [ -n "$_mib3_json" ] || continue
    _mib3_wh=$(printf '%s' "$_mib3_json" | awk '
    { n=split($0,parts,"},")
      for (i=1;i<=n;i++) { p=parts[i]
        if (p ~ /"name"[[:space:]]*:[[:space:]]*"navi-kombi-(renderingsurface|display)"/) {
          w=""; h=""
          if (match(p,/"width"[[:space:]]*:[[:space:]]*[0-9]+/)) { s=substr(p,RSTART,RLENGTH); sub(/.*:/,"",s); gsub(/[^0-9]/,"",s); w=s }
          if (match(p,/"height"[[:space:]]*:[[:space:]]*[0-9]+/)) { s=substr(p,RSTART,RLENGTH); sub(/.*:/,"",s); gsub(/[^0-9]/,"",s); h=s }
          if (w!="" && h!="") { print w, h; exit } } } }')
    _mib3_w=${_mib3_wh%% *}; _mib3_h=${_mib3_wh#* }
    [ "$_mib3_wh" != "$_mib3_w" ] || _mib3_h=""
    case "$_mib3_w:$_mib3_h" in *[!0-9:]*) ;; *:*)
      if [ -n "$_mib3_w" ] && [ -n "$_mib3_h" ] && [ "$_mib3_w" -ge 320 ] && [ "$_mib3_w" -le 4096 ] \
         && [ "$_mib3_h" -ge 200 ] && [ "$_mib3_h" -le 2160 ]; then
        MIB3_CLUSTER_W=$_mib3_w; MIB3_CLUSTER_H=$_mib3_h; return 0
      fi ;; esac
  done
}

mib3_write_shim_cfg() {   # <enabled> <mode> <eta> <w> <h> [url] [va_initial]
  _mib3_en=$(mib3_norm_enabled "${1:-}"); _mib3_md=$(mib3_norm_mode "${2:-}")
  _mib3_et=$(mib3_norm_eta "${3:-}"); _mib3_w="${4:-}"; _mib3_h="${5:-}"
  case "$_mib3_w" in ''|*[!0-9]*) _mib3_w=1280 ;; esac
  case "$_mib3_h" in ''|*[!0-9]*) _mib3_h=480 ;; esac
  if [ "$_mib3_en" = off ]; then _mib3_add=0; _mib3_nt=off; else _mib3_add=1; _mib3_nt=filter; fi
  _mib3_url="${6:-}"; _mib3_vi="${7:-}"
  [ -n "$_mib3_url" ] || _mib3_url=$(mib3_mode_url "$_mib3_md" "$_mib3_et")
  [ -n "$_mib3_vi" ] || _mib3_vi=$(mib3_mode_vi "$_mib3_md")
  _mib3_cfg="${MIB3_SHIM_CFG:-/dev/shm/mib3shim.cfg}"
  _mib3_tmp="${_mib3_cfg%/*}/.${_mib3_cfg##*/}.$$"
  cat > "$_mib3_tmp" <<EOF
MIB3_SHIM_GATE=1
MIB3_SHIM_ADD=$_mib3_add
MIB3_SHIM_SINK=helper
MIB3_SHIM_FPS=60
MIB3_SHIM_W=$_mib3_w
MIB3_SHIM_H=$_mib3_h
MIB3_SHIM_NAVTEXT=$_mib3_nt
MIB3_SHIM_PPID=on
MIB3_SHIM_VIEWAREAS=1
MIB3_SHIM_VA_COUNT=6
MIB3_SHIM_VA_VISIBLE=0
MIB3_SHIM_VA_NOOUTSIDE=1
MIB3_SHIM_VA_INITIAL=$_mib3_vi
MIB3_SHIM_URL=$_mib3_url
MIB3_SHIM_CMDACK=1
EOF
  if [ "$_mib3_w" = 1280 ] && [ "$_mib3_h" = 480 ]; then
    cat >> "$_mib3_tmp" <<'EOF'
MIB3_SHIM_VA0=0,0,1280,480,0,0,1280,480
MIB3_SHIM_VA1=0,0,1280,480,462,60,350,365
MIB3_SHIM_VA2=0,0,1280,480,0,10,1280,400
MIB3_SHIM_VA3=0,0,1280,480,45,60,1210,365
MIB3_SHIM_VA4=0,0,1280,480,0,0,1280,440
MIB3_SHIM_VA5=0,0,1280,480,45,60,1190,365
EOF
  fi
  chmod 644 "$_mib3_tmp" 2>/dev/null || true
  chsmack -a common::lib "$_mib3_tmp" >/dev/null 2>&1 || true
  mv -f "$_mib3_tmp" "$_mib3_cfg"
  MIB3_CFG_ENABLED=$_mib3_en; MIB3_CFG_MODE=$_mib3_md; MIB3_CFG_ETA=$_mib3_et
  MIB3_CFG_W=$_mib3_w; MIB3_CFG_H=$_mib3_h; MIB3_CFG_ADD=$_mib3_add
  MIB3_CFG_NAVTEXT=$_mib3_nt; MIB3_CFG_URL=$_mib3_url; MIB3_CFG_VI=$_mib3_vi
}
