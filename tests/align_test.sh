#!/bin/bash
# res_codec_align test: caller (sip_amr_test.py variant $1) -> Dial -> UAS (variant $2) through the endpoint
# $AMR_TEST_CALLEE_EP (e.g. a G.722-only phone endpoint): which codec does each leg get, is there transcoding?
# usage: align_test.sh phone g722   (needs sip_amr_test.py and uas.py from asterisk-amr/tests in this directory)
# env: AMR_TEST_HOST, AMR_TEST_USER (caller endpoint), AMR_TEST_CONTEXT, AMR_TEST_CALLEE_EP,
#      AMR_TEST_CALLEE_OFFER (codecs offered to the callee, e.g. g722 - for a caller without the callee's codec),
#      AMR_TEST_DIAL_OPTS (e.g. T: DTMF hooks keep the bridge a simple_bridge, as with real dialplans);
#      every test call ends after 60 s at the latest (Dial option S), even if the test caller dies
cd "$(dirname "$0")"
H=${AMR_TEST_HOST:-127.0.0.1}; U=${AMR_TEST_USER:-amrtest}; C=${AMR_TEST_CONTEXT:-default}; EP=${AMR_TEST_CALLEE_EP:-$U}
B="$AMR_TEST_DIAL_OPTS"
if [ -n "$AMR_TEST_CALLEE_OFFER" ]; then
  asterisk -rx "dialplan add extension s,1,Set(PJSIP_MEDIA_OFFER(audio)=$AMR_TEST_CALLEE_OFFER) into aligntestoffer" >/dev/null
  asterisk -rx "dialplan add extension s,2,Return() into aligntestoffer" >/dev/null
  B="${B}b(aligntestoffer^s^1)"
fi
asterisk -rx "dialplan add extension 9996,1,Dial(PJSIP/$EP/sip:uas@$H:5099,10,S(60)$B) into $C" >/dev/null
pkill -f "[u]as.py 5099"; while ss -uln | grep -q ":5099 "; do sleep 0.2; done
AMR_TEST_HOST=$H timeout 25 python3 -I uas.py 5099 $2 /tmp/uas.bin 4 > /tmp/uas.log 2>&1 &
u=$!; sleep 0.5
timeout 30 python3 -I sip_amr_test.py 9996 $1 recv:/tmp/caller.bin 20 0 > /tmp/caller.log 2>&1 &
c=$!; sleep 4
grep ANSWER /tmp/caller.log | sed 's/^/  caller got /'
for ch in $(asterisk -rx "core show channels concise" | cut -d! -f1 | grep -E "PJSIP/($U|$EP)-"); do
  echo "  $ch: $(asterisk -rx "core show channel $ch" | grep -E "NativeFormats|ReadTranscode|WriteTranscode" | tr -s ' ' | tr '\n' ' ')"
done
asterisk -rx "bridge show all" | awk 'NR>1{print "  bridge technology: "$5}'
wait $c; wait $u; echo "  caller log: $(tr "\n" " " < /tmp/caller.log)"; echo "  uas log: $(cat /tmp/uas.log)"
asterisk -rx "dialplan remove extension 9996@$C" >/dev/null
[ -n "$AMR_TEST_CALLEE_OFFER" ] && asterisk -rx "dialplan remove context aligntestoffer" >/dev/null
