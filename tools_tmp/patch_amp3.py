import sys
P=sys.argv[1]
s=open(P,"rb").read().decode("utf-8")
assert "\r" not in s
a0=s.index("static void rearmSpeakerAmpIfStarted("); a1=s.index("\n}\n",a0)+3
fn=s[a0:a1]
def sub(old,new):
    global fn
    if s.count(old)!=1 or fn.count(old)!=1: sys.exit(f"STOP: {s.count(old)} matches: {old!r}")
    fn=fn.replace(old,new)
A="    const uint16_t before = aw88298ReadReg(0x01);  // SYSST, for the log\n"
sub(A,A+"    const uint16_t lvlBefore = aw88298ReadReg(0x0C);  // should already be 0x0064\n")
H='''    aw88298WriteReg(0x04, 0x4000);  // I2SEN=0 (as M5Unified does on end)
    vTaskDelay(pdMS_TO_TICKS(2));
'''
T="    aw88298WriteReg(0x04, 0x4040);  // I2SEN=1 AMPPD=0 PWDN=0 (as M5Unified does on begin)\n"
M='''    // Write again the whole set M5Unified writes on begin (_speaker_enabled_cb_cores3):
    // 24-dic one start played crackling and far too loud with only the 0x04 toggle,
    // as if a register had been written wrong. 0x0C is the amp's own fixed level
    // (M5Unified's value); the volume the person sets is M5.Speaker.setVolume.
    static constexpr uint8_t kRateTbl[] = {4, 5, 6, 8, 10, 11, 15, 20, 22, 44};
    size_t reg06 = 0;
    const size_t rate = (M5.Speaker.config().sample_rate + 1102) / 2205;
    while (rate > kRateTbl[reg06] && ++reg06 < sizeof(kRateTbl)) {}
    reg06 |= 0x14C0;  // I2SBCK=0 (BCK mode 16*2)
    aw88298WriteReg(0x61, 0x0673);  // boost mode disabled
    aw88298WriteReg(0x05, 0x0008);  // RMSE=0 HAGCE=0 HDCCE=0 HMUTE=0
    aw88298WriteReg(0x06, (uint16_t)reg06);
    aw88298WriteReg(0x0C, 0x0064);  // amp level, as M5Unified (full)
'''
sub(H+T,H+M+T)
sub('''sysst=0x%04X -> 0x%04X\\n", tag,
                  (unsigned)before, (unsigned)after);''','''sysst=0x%04X -> 0x%04X lvl=0x%04X\\n", tag,
                  (unsigned)before, (unsigned)after, (unsigned)lvlBefore);''')
open(P,"wb").write((s[:a0]+fn+s[a1:]).encode("utf-8"))
print("patched")
