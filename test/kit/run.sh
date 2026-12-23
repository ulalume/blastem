#!/bin/sh
# Smoke tests of the test-run options: test/kit/run.sh BLASTEM. Exit 1 if any check fails.
# The ROMs come from rom.s (build.sh). PNG hashes are fixed: BlastEm bundles zlib.
B="$1"
[ -x "$B" ] || { echo "usage: $0 BLASTEM" >&2; exit 2; }
cd "$(dirname "$0")"
T=out; rm -rf "$T"; mkdir -p "$T"
SHOT_SHA=45d27ae71cbeb9dac74c2a7281dd1d5815e73b2905149b120b551b02d362a930
fails=0
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -c1-64; else shasum -a 256 "$1" | cut -c1-64; fi; }
check() { # name expected actual
	if [ "$2" = "$3" ]; then echo "ok   $1"; return; fi
	echo "FAIL $1: expected $2, got $3"; fails=$((fails + 1))
	[ -f "$T/$1.log" ] && tail -n 5 "$T/$1.log" | sed 's/^/     /'
}
run() { # expected-exit name args...
	want=$1; name=$2; shift 2
	"$B" "$@" >"$T/$name.log" 2>&1
	check "$name" "exit $want" "exit $?"
}
H="--headless --no-stale-check"
run 0 pass $H pass.bin
run 1 fail $H fail.bin
run 0 divu $H divu.bin
run 124 timeout $H --timeout 120 hang.bin
run 101 freeze $H freeze.bin
# halt.bin enters the debugger: it takes commands from stdin; when they end, a run without a window ends too
run 101 debugger-eof $H halt.bin </dev/null
check debugger-eof-line 1 "$(grep -c "no more commands on standard input" "$T/debugger-eof.log")"
run 101 debugger-eof-b -b 30 halt.bin </dev/null
check debugger-eof-b-line 1 "$(grep -c "no more commands on standard input" "$T/debugger-eof-b.log")"
printf 'c\n' > "$T/continue"
run 0 debugger-continue $H halt.bin <"$T/continue"
run 0 debugger-continue-b -b 30 halt.bin <"$T/continue"
run 0 shot $H --script shot.script --out "$T" screen.bin
check shot-png "$SHOT_SHA" "$(sha "$T/shot.png" 2>/dev/null)"
grep -q "KIT SCRIPT .* expect ok START" "$T/shot.log"; check expect-ok 0 $?
run 100 expect-fail $H --script expect-fail.script screen.bin
run 100 bad-script $H --script bad.script screen.bin
run 100 no-script $H --script missing.script screen.bin
printf '10 log held\n' > "$T/hold.script"; printf 'script %s/hold.script\nscriptend hold\n' "$T" > "$T/hold.init"
run 0 init-hold $H --init "$T/hold.init" hang.bin
grep -q "KIT SCRIPT hold frame=10" "$T/init-hold.log"; check init-hold-line 0 $?
# --snap-stable skips the display-off and one-colour frames
run 0 snap $H --snap-stable "$T/snap.png" blank.bin
check snap-png 829ca98313cedab9ea0d8527113b33a813e6d024e24185398db19d8ddb786511 "$(sha "$T/snap.png" 2>/dev/null)"
run 124 snap-one-colour $H --timeout 60 --snap-stable "$T/none.png" screen.bin
[ ! -f "$T/none.png" ]; check snap-none 0 $?
run 0 prof-out $H --script shot.script --prof-out kit.txt --out "$T" screen.bin
grep -q "^KIT SCRIPT" "$T/shot.log" && ! grep -q "^KIT" "$T/prof-out.log" && grep -q "^KIT SCRIPT" "$T/kit.txt"; check prof-out-file 0 $?
# --sym (nm text; wait_line in blank.bin) and prof hits: the KIT HIT lines add up to the KIT PROF rows
printf '000002f6 t wait_line\n' > "$T/blank.nm"
printf 'prof func w wait_line+0\nprof log on\nprof hits on\nprof func x nope\n' > "$T/hits.init"
run 124 hits $H --timeout 80 --sym "$T/blank.nm" --init "$T/hits.init" blank.bin
check hits-sum "60 ok" "$(awk '$2=="HIT"&&$4=="w"{split($6,c,"=");h++;s+=c[2]} $2=="PROF"{for(i=4;i<=NF;i++){split($i,a,/[=:]/);if(a[1]=="w"){ph+=a[3];ps+=a[2]}}} END{print h, (h==ph&&s==ps?"ok":"differ")}' "$T/hits.log")"
grep -q "unknown symbol or bad address 'nope'" "$T/hits.log"; check sym-unknown 0 $?
run 125 sym-missing $H --sym "$T/none.nm" pass.bin
# KIT HIT end= rises; a name filter keeps only that bracket; logframes cycles stamps KDEBUG lines
printf 'prof func w wait_line\nprof lap s wait_line\nprof log on\nprof hits on s\n' > "$T/hits2.init"
run 124 hits-filter $H --timeout 80 --sym "$T/blank.nm" --init "$T/hits2.init" blank.bin
check hits-filter-lines "360 0 rising" "$(awk '$2=="HIT"{if($4=="s")s++;else o++;split($8,e,"=");if(e[2]+0<=p)bad=1;p=e[2]+0} END{print s+0, o+0, (bad?"not":"rising")}' "$T/hits-filter.log")"
printf 'logframes cycles\n' > "$T/lfc.init"
run 0 logframes-cycles $H --init "$T/lfc.init" pass.bin
grep -qE '^KDEBUG MESSAGE: ROMTEST_EXIT 0 @f[0-9]+c[0-9]+$' "$T/logframes-cycles.log"; check logframes-cycles-line 0 $?
# ramdump from the control socket (--init: frame 0) and a script line (frame 30), both under --out;
# KITRDMP1 header: frame, 19 registers, 64 KB RAM; sr (register 17) in supervisor mode, IPL 7
printf 'ramdump ram0.bin\n' > "$T/rd.init"
printf '30 ramdump ram30.bin\n31 exit 0\n' > "$T/rd.script"
run 0 ramdump $H --init "$T/rd.init" --script "$T/rd.script" --out "$T" blank.bin
check ramdump-file "KITRDMP1 30 19 65536 65632 27" "$(head -c 8 "$T/ram30.bin") $(od -An -tu4 -j8 -N12 "$T/ram30.bin" | tr -s ' \n' '  ' | sed 's/^ //;s/ $//') $(wc -c < "$T/ram30.bin" | tr -d ' ') $(od -An -tx1 -j89 -N1 "$T/ram30.bin" | tr -d ' \n')"
check ramdump-lines "2" "$(grep -cE '^KIT RDUMP frame=(0|30) file=.*ram(0|30)\.bin$' "$T/ramdump.log")"
# watchlog stack: blank.bin's "bsr wait_line" pushes its return address; each write of its low word
# is followed by a KIT WATCHSTACK line whose first entry (+0) is that return address
printf 'watchlog add fffdfe\nwatchlog stack 4\nwatchlog stack x\n' > "$T/ws.init"
run 124 watchstack $H --timeout 3 --init "$T/ws.init" blank.bin
check watchstack-lines "6 ok" "$(awk '$2=="WATCH"&&$6~/^addr=/{n++;split($7,v,"=");getline s;if(s!~("^KIT WATCHSTACK sp=fffdfc \\+0:00" v[2]))bad=1} END{print n+0, (bad?"bad":"ok")}' "$T/watchstack.log")"
grep -q "expected 'watchlog stack <n>'" "$T/watchstack.log"; check watchstack-usage 0 $?
# hud gamefps: an address, a symbol name (it wins over hex: add), 0x for the address; a wrong word warns and
# changes nothing. hud idle and watchlog add read addresses the same way; a variable's symbol has SGDK's e0ff....,
# the same address as ff....
printf '000002f6 t wait_line\n00000300 t add\ne0fffdfe b stack_word\n' > "$T/hud.nm"
printf 'hud on\nhud gamefps 2f6\nhud gamefps wait_line\nhud gamefps add\nhud gamefps 0xadd\nhud gamefps nope\nhud gamefps\nhud idle nope\nwatchlog add nope\nwatchlog add stack_word\n' > "$T/hud.init"
run 124 hud-addr $H --timeout 3 --sym "$T/hud.nm" --init "$T/hud.init" blank.bin
check hud-gamefps "2f6 2f6 300 add" "$(sed -n 's/^KIT HUD gamefps=//p' "$T/hud-addr.log" | tr -d '\r' | tr '\n' ' ' | sed 's/ $//')"
check hud-usage "2 1 1" "$(grep -c "expected 'hud gamefps <addr>'" "$T/hud-addr.log") $(grep -c "expected 'hud idle <addr|auto>'" "$T/hud-addr.log") $(grep -c "expected 'watchlog add <addr>'" "$T/hud-addr.log")"
check hud-watch-name 6 "$(grep -ci '^KIT WATCH .*addr=fffdfe' "$T/hud-addr.log")"
printf 'hud gamefps wait_line\n' > "$T/hud2.init"
run 124 hud-no-sym $H --timeout 3 --init "$T/hud2.init" blank.bin
grep -q "names need --sym" "$T/hud-no-sym.log" && ! grep -q "^KIT HUD" "$T/hud-no-sym.log"; check hud-no-sym-warning 0 $?
# --odd-check: every odd word/long access and the odd jmp of odd.bin once per PC, no byte or MOVEP access
run 0 odd-off $H odd.bin
grep -q "KIT ODD" "$T/odd-off.log"; check odd-off-lines 1 $?
run 0 odd-none $H --odd-check pass.bin
grep -q "^KIT ODD total pcs=0 accesses=0$" "$T/odd-none.log"; check odd-none-lines 0 $?
printf '0000024c t odd_loop\n00000288 t odd_sub\n' > "$T/odd.nm"
run 103 odd $H --odd-check --sym "$T/odd.nm" odd.bin
cat > "$T/odd.want" <<'END'
pc=24c addr=ff0101 size=16 read odd_loop+0
pc=252 addr=ff0103 size=16 write odd_loop+6
pc=256 addr=ff0101 size=32 read odd_loop+a
pc=258 addr=ff0105 size=32 write odd_loop+c
pc=25c addr=ff00fd size=32 write odd_loop+10
pc=264 addr=ff0101 size=16 write odd_loop+18
pc=268 addr=ff0101 size=32 read odd_loop+1c
pc=26c addr=ff0101 size=16 read odd_loop+20
pc=26e addr=ff0101 size=16 read odd_loop+22
pc=284 addr=ff02fd size=32 write odd_loop+38
pc=28e addr=ff0201 size=32 read odd_sub+6
pc=2b6 addr=ff0401 size=16 fetch odd_sub+2e
total pcs=12 accesses=13
END
sed -n 's/^KIT ODD \(frame=[0-9]* \)\{0,1\}//p' "$T/odd.log" | tr -d '\r' > "$T/odd.got"
cmp -s "$T/odd.want" "$T/odd.got"; check odd-lines 0 $?
printf 'total 1000 1%%\nn 7 exact last\n' > "$T/base-ok.txt"
printf 'total 900 1%%\n' > "$T/base-bad.txt"
printf 'total 1000 1%%\nnope 1 exact\n' > "$T/base-key.txt"
run 0 bench-ok $H --bench "$T/base-ok.txt" bench.bin
run 102 bench-bad $H --bench "$T/base-bad.txt" bench.bin
run 100 bench-key $H --bench "$T/base-key.txt" bench.bin
run 100 bench-none $H --bench "$T/none.txt" bench.bin
run 0 bench-write $H --bench "$T/new.txt" --bench-write bench.bin
grep -q "^total  *1000  *1%" "$T/new.txt"; check bench-write-file 0 $?
# --ctrl / --send: START from the socket (commands apply between frames: a down and an up sent
# together cancel out), the script then exits 7
"$B" $H --ctrl "$T/ctl" --script send.script --timeout 6000 screen.bin >"$T/send-run.log" 2>&1 &
pid=$!
# retry until the instance listens (no test -S: Git Bash may not see Windows AF_UNIX sockets)
i=0; while :; do
	"$B" --send "$T/ctl" "frame; pad 1 down start" >"$T/send.log" 2>&1; r=$?
	{ [ $r = 0 ] || [ $i -ge 50 ]; } && break; sleep 0.1; i=$((i + 1))
done
check send "exit 0" "exit $r"
wait $pid; check send-run "exit 7" "exit $?"
# stale ROM: a Makefile newer than the ROM
mkdir -p "$T/proj/out"; cp pass.bin "$T/proj/out/rom.bin"; touch -t 202001010000 "$T/proj/out/rom.bin"; touch "$T/proj/Makefile"
"$B" --headless "$T/proj/out/rom.bin" >"$T/stale.log" 2>&1
grep -q "is older than Makefile" "$T/stale.log"; check stale-warning 0 $?
run 125 usage --bogus pass.bin
run 125 no-rom --headless
run 125 missing-rom --headless missing.bin
"$B" --help | grep -q -- "--headless"; check help 0 $?
[ $fails = 0 ] && echo "all passed" || echo "$fails failed"
[ $fails = 0 ]
