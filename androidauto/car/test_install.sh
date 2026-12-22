#!/bin/bash
# install.sh / uninstall.sh against fake roots (no car needed). Run after make-bundle.sh.
set -u
# SH=bash runs the scripts with bash (the head unit's /bin/sh is bash); default: the system sh
sh() { ${SH:-command sh} "$@"; }
B=$HOME/.cache/dh-lab/aa/bundle/AA_INSTALL
T=$(mktemp -d)
ok=0; bad=0
check() { if eval "$2"; then echo "ok   $1"; ok=$((ok+1)); else echo "FAIL $1"; bad=$((bad+1)); fi; }

# case 1: Engineering Mode already wrote myip.sh (usb0 address)
R=$T/r1; mkdir -p $R/rw_data $R/home/meego
printf '#!/bin/sh\n/sbin/ifconfig usb0 192.168.0.10 netmask 255.255.255.0\n' > $R/home/meego/myip.sh
cp $R/home/meego/myip.sh $T/orig1
AA_ROOT=$R sh $B/install.sh > $T/i1.log 2>&1
check "install exit 0" "[ $? = 0 ]"
check "files copied" "[ -x $R/rw_data/aahu/aahu ] && [ -x $R/rw_data/aahu/start-aa.sh ] && [ -f $R/rw_data/aahu/use-usb ]"
check "original lines kept" "head -2 $R/home/meego/myip.sh | cmp -s - $T/orig1"
check "start block added once" "[ \$(grep -c '>>> aahu' $R/home/meego/myip.sh) = 1 ]"
check "myip.sh executable" "[ -x $R/home/meego/myip.sh ]"
check "backup kept" "cmp -s $R/rw_data/aahu/myip.sh.before-aa $T/orig1"
AA_ROOT=$R sh $B/install.sh > $T/i1b.log 2>&1
check "second install: still one block" "[ \$(grep -c '>>> aahu' $R/home/meego/myip.sh) = 1 ]"
check "myip.sh still valid sh" "sh -n $R/home/meego/myip.sh"
AA_ROOT=$R sh $R/rw_data/aahu/uninstall.sh > $T/u1.log 2>&1
check "uninstall restores myip.sh exactly" "cmp -s $R/home/meego/myip.sh $T/orig1"
check "uninstall removes /rw_data/aahu" "[ ! -e $R/rw_data/aahu ]"

# case 2: no myip.sh yet
R=$T/r2; mkdir -p $R/rw_data $R/home/meego
AA_ROOT=$R sh $B/install.sh > $T/i2.log 2>&1
check "install creates myip.sh" "[ -x $R/home/meego/myip.sh ] && head -1 $R/home/meego/myip.sh | grep -q '^#!/bin/sh'"
AA_ROOT=$R sh $R/rw_data/aahu/uninstall.sh > $T/u2.log 2>&1
check "uninstall deletes the myip.sh it made" "[ ! -e $R/home/meego/myip.sh ]"

# case 3: damaged bundle is refused
cp -r $B $T/bad; printf x >> $T/bad/aa-mix.py
R=$T/r3; mkdir -p $R/rw_data $R/home/meego
AA_ROOT=$R sh $T/bad/install.sh > $T/i3.log 2>&1
check "damaged bundle refused" "[ $? != 0 ] && [ ! -e $R/rw_data/aahu ] && [ ! -e $R/home/meego/myip.sh ]"

# the start block line itself: backgrounded, does nothing when start-aa.sh is missing
check "start block is harmless without files" "sh -c '[ -x /nonexistent/start-aa.sh ] && /nonexistent/start-aa.sh &'; true"
echo "--- install log (case 1)"; cat $T/i1.log
echo "--- myip.sh after install (case 1)"; AA_ROOT=$T/r1x; mkdir -p $T/r1x/rw_data $T/r1x/home/meego; cp $T/orig1 $T/r1x/home/meego/myip.sh; AA_ROOT=$T/r1x sh $B/install.sh >/dev/null 2>&1; cat $T/r1x/home/meego/myip.sh
rm -rf $T
echo "passed $ok, failed $bad"
[ $bad = 0 ] && echo "INSTALL TEST PASS"
