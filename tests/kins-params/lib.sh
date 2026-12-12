# Sourced by the test.sh of each module's directory.  Each builds the
# realtime checker under its own name, paritycheck_ and the directory,
# so tests running side by side never install over a module another one
# is loading.
KP=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PARITYCHECK=paritycheck_$(basename "$PWD" | tr - _)
export PARITYCHECK
sed "s/paritycheck/$PARITYCHECK/g" "$KP/paritycheck.c" > "$PARITYCHECK.c"
halcompile --install "$PARITYCHECK.c" >/dev/null
rm -f "$PARITYCHECK.c"

# One hal file per module.  The checker evaluates the module in realtime
# through the classic entry points and publishes the answers; check.py
# evaluates it through the non-realtime loader, kinsDescribe() and the
# parameter block, and compares.  Where they disagree the module keeps
# state its table does not declare.
# ONLY=<module> in the environment runs the entries for that module alone
run() {
    local loadrt="$1" setp="$2" parms="$3" ktype="$4"
    local module coords sparm joints frompose pose jnt orient posejoint tool rtparms hal tok
    case "$loadrt" in "${ONLY:-}"*) ;; *) return 0 ;; esac
    module=${loadrt%% *}
    coords=""; sparm=""
    for tok in $loadrt; do
        case "$tok" in
            coordinates=*) coords=${tok#coordinates=} ;;
            sparm=*) sparm=${tok#sparm=} ;;
        esac
    done
    joints=3; frompose=0; pose="0,0,0,0,0,0,0,0,0"; jnt="10,20,30,40,50,60,70,80,90"
    # the two rotaries that orient the tool, "primary,secondary", or "-"
    # where the machine has no such pair and "no-frame" where the module
    # reports no tool frame at all, which most of the tree still does
    orient="no-frame"
    # the rotary whose sign G53.1 P names, the same three ways; where the
    # entry gives none, what it gives for the pair
    posejoint=""
    # a tool offset x,y,z both sides evaluate under, as motion hands it over
    tool="-"
    for tok in $parms; do
        case "$tok" in
            joints=*) joints=${tok#joints=} ;;
            frompose=*) frompose=${tok#frompose=} ;;
            pose=*) pose=${tok#pose=} ;;
            jnt=*) jnt=${tok#jnt=} ;;
            orient=*) orient=${tok#orient=} ;;
            posejoint=*) posejoint=${tok#posejoint=} ;;
            tool=*) tool=${tok#tool=} ;;
        esac
    done
    [ -n "$posejoint" ] || posejoint=$orient
    # what the module under test is loaded with: everything but our own words
    rtparms=$(printf ' %s ' "$parms" | sed 's/ orient=[^ ]*//g; s/ posejoint=[^ ]*//g')
    hal=$(mktemp --suffix=.hal)
    { if [ -n "${CORE:-}" ]; then printf 'loadrt %s\n' "$CORE"; fi
      printf 'loadrt %s\n' "$loadrt"
      printf '%s\n' "$setp"
      printf 'loadrt %s %s ktype=%s\n' "$PARITYCHECK" "$rtparms" "${ktype:-0}"
      # halcmd keeps quotes, so an absent value travels as a dash
      printf 'loadusr -w python3 %s/check.py %s %s %s %s %s %s %s %s %s %s %s\n' \
             "$KP" "$module" "$joints" "${coords:--}" "${ktype:-0}" "$frompose" "$pose" "$jnt" "${sparm:--}" "$orient" "$posejoint" "$tool"
    } > "$hal"
    if [ "$tool" = "-" ]; then
        echo "=== $loadrt type ${ktype:-0}"
    else
        echo "=== $loadrt type ${ktype:-0} tool $tool"
    fi
    halrun -f "$hal"
    rm -f "$hal"
}
