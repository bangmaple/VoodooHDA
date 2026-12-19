// micledd 1.0 - HP mic-mute key LED follows the macOS microphone mute (HP ProBook 4 G1i 14, VoodooHDA x3m).
//
// The LED is wired to the Realtek ALC236 codec (GPIO / pin VREF / coef, like every HP ALC236 laptop on Linux), but the
// internal mic is the Intel DMIC (ArlDmic), which VoodooHDA does not own. So this agent watches the *default input
// device* (whatever it is: DMIC, headset mic, USB) and tells VoodooHDA x3m to light the LED while it is muted
// (mute property 1, or input volume 0 when the device has no mute property - the same rule hpfnkeysd uses).
// Steady on while muted, like HP's Windows driver; no blinking.
//
//   micledd [--mode N]       agent (LaunchAgent): keep the LED in sync. N = LED wiring, default 1:
//                            1 GPIO0 high=on  2 GPIO0 low=on  3 pin 0x1a VREF80  4 coef 0x35 (2=on)  5 coef 0x35 inverted
//   micledd --set N 0|1      one write, print the codec readback
//   micledd --status         readback only (also ioreg -rc VoodooHDADevice | grep MicLED)
//   micledd --test           try modes 1..5 one by one and ask whether the LED is lit; ends with --off
//   micledd --off            mode 0: put back the registers saved at the first write (LED path off)
// Needs VoodooHDA x3m (action 0x4d4c....); older VoodooHDA answers kIOReturnBadArgument, boot-arg vhda-micled=0
// answers kIOReturnNotPermitted. No permission (TCC) is needed: reading a mute property is not recording.
#include <CoreAudio/CoreAudio.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ACTION_MICLED 0x4d4c0000u

static int gMode = 1;
static dispatch_queue_t gQ;
static AudioObjectID gDev = kAudioObjectUnknown;
static int gLast = -1;   // last state sent OK (-1 = none)

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char ts[32]; time_t t = time(NULL); strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    va_list ap; va_start(ap, fmt);
    printf("%s micledd: ", ts); vprintf(fmt, ap); printf("\n"); fflush(stdout);
    va_end(ap);
}

// mode 0..5, state 0/1, or 2 = read only (0x60-0x7f would be SetMath on an older VoodooHDA). Returns IOKit status; r[6] gets the readback.
static kern_return_t ledCall(int mode, int state, uint32_t r[6]) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("VoodooHDADevice"));
    if (!s) return kIOReturnNotFound;
    io_connect_t c; kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &c);
    IOObjectRelease(s);
    if (kr != KERN_SUCCESS) return kr;
    uint32_t in = ACTION_MICLED | ((uint32_t)mode & 0xff) << 8 | ((uint32_t)state & 0xff);
    size_t outsz = 6 * sizeof(uint32_t);
    memset(r, 0, outsz);
    kr = IOConnectCallStructMethod(c, 0, &in, sizeof in, r, &outsz);
    IOServiceClose(c);
    return kr;
}

static void printReadback(const uint32_t r[6]) {
    printf("mode %u state %u  GPIO mask %02x dir %02x data %02x  pin 0x1a ctl %02x  coef 0x35 %04x  sets %u\n",
           r[0], r[1], (r[2] >> 16) & 0xff, (r[2] >> 8) & 0xff, r[2] & 0xff, r[3] & 0xff, r[4] & 0xffff, r[5]);
}

static int devMuted(AudioObjectID dev) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeInput, kAudioObjectPropertyElementMain};
    UInt32 v = 0, sz = sizeof v;
    if (AudioObjectHasProperty(dev, &a) && AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &v) == noErr && v) return 1;
    for (UInt32 el = 0; el <= 2; el++) {   // first volume element that exists decides (hpfnkeysd's fallback mute)
        AudioObjectPropertyAddress b = {kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeInput, el};
        Float32 f = 1; sz = sizeof f;
        if (AudioObjectHasProperty(dev, &b) && AudioObjectGetPropertyData(dev, &b, 0, NULL, &sz, &f) == noErr) return f <= 0.0f;
    }
    return 0;
}

static OSStatus onChange(AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress *addrs, void *ref);

static void watchDevice(AudioObjectID dev, int add) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeInput, kAudioObjectPropertyElementMain};
    if (AudioObjectHasProperty(dev, &a))
        add ? AudioObjectAddPropertyListener(dev, &a, onChange, NULL) : AudioObjectRemovePropertyListener(dev, &a, onChange, NULL);
    for (UInt32 el = 0; el <= 2; el++) {
        AudioObjectPropertyAddress b = {kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeInput, el};
        if (AudioObjectHasProperty(dev, &b))
            add ? AudioObjectAddPropertyListener(dev, &b, onChange, NULL) : AudioObjectRemovePropertyListener(dev, &b, onChange, NULL);
    }
}

static void ledSync(const char *why) {   // on gQ
    AudioObjectPropertyAddress d = {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectID dev = kAudioObjectUnknown; UInt32 sz = sizeof dev;
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &d, 0, NULL, &sz, &dev);
    if (dev != gDev) {
        if (gDev != kAudioObjectUnknown) watchDevice(gDev, 0);
        gDev = dev;
        if (dev != kAudioObjectUnknown) watchDevice(dev, 1);
    }
    int muted = dev != kAudioObjectUnknown && devMuted(dev);
    if (muted == gLast) return;
    uint32_t r[6];
    kern_return_t kr = ledCall(gMode, muted, r);
    if (kr == KERN_SUCCESS) {
        gLast = muted;
        say("%s: input %u %s -> LED %s (mode %d, gpio %06x pin1a %02x coef35 %04x)", why, dev, muted ? "muted" : "live",
            muted ? "on" : "off", gMode, r[2], r[3] & 0xff, r[4] & 0xffff);
    } else {
        static kern_return_t lastErr;
        if (kr != lastErr) say("%s: LED call failed 0x%x (VoodooHDA x3m loaded? vhda-micled=0?)", why, kr);
        lastErr = kr;
    }
}

static OSStatus onChange(AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress *addrs, void *ref) {
    dispatch_async(gQ, ^{ ledSync("change"); });
    return noErr;
}

static int test(void) {
    static const char *names[] = {"", "GPIO0 high", "GPIO0 low", "pin 0x1a VREF80", "coef 0x35 on=2", "coef 0x35 inverted"};
    uint32_t r[6]; char line[16]; int found = 0;
    printf("Watch the orange LED on the mic-mute key. Each mode turns the LED path ON for you to judge.\n");
    for (int m = 1; m <= 5; m++) {
        kern_return_t kr = ledCall(m, 1, r);
        if (kr != KERN_SUCCESS) { printf("mode %d: call failed 0x%x\n", m, kr); return 1; }
        printf("mode %d (%s): ", m, names[m]); printReadback(r);
        printf("  Is the LED lit now? [y/N] "); fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        if (line[0] == 'y' || line[0] == 'Y') {
            ledCall(m, 0, r);
            printf("  now OFF - is the LED dark? [y/N] "); fflush(stdout);
            if (fgets(line, sizeof line, stdin) && (line[0] == 'y' || line[0] == 'Y')) { found = m; break; }
        }
    }
    ledCall(0, 0, r);   // restore every register touched
    if (found) printf("\nRESULT: mode %d. Install the agent with: bash install.sh agent %d\n", found, found);
    else printf("\nRESULT: no mode lit the LED (registers restored). Report this; the LED is then not on the codec.\n");
    return found ? 0 : 3;
}

int main(int argc, char **argv) {
    uint32_t r[6]; kern_return_t kr;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) { gMode = atoi(argv[++i]); if (gMode < 1 || gMode > 5) { fprintf(stderr, "mode 1..5\n"); return 2; } }
        else if (!strcmp(argv[i], "--status")) { kr = ledCall(0, 2, r); if (kr) { printf("call failed 0x%x\n", kr); return 1; } printReadback(r); return 0; }
        else if (!strcmp(argv[i], "--off")) { kr = ledCall(0, 0, r); if (kr) { printf("call failed 0x%x\n", kr); return 1; } printReadback(r); return 0; }
        else if (!strcmp(argv[i], "--test")) return test();
        else if (!strcmp(argv[i], "--set") && i + 2 < argc) {
            int m = atoi(argv[i + 1]), s = atoi(argv[i + 2]);
            if (m < 0 || m > 5 || s < 0 || s > 1) { fprintf(stderr, "--set MODE(0..5) STATE(0|1)\n"); return 2; }
            kr = ledCall(m, s, r); if (kr) { printf("call failed 0x%x\n", kr); return 1; } printReadback(r); return 0;
        } else { fprintf(stderr, "usage: micledd [--mode 1..5] | --set M S | --status | --test | --off\n"); return 2; }
    }
    gQ = dispatch_queue_create("micledd", DISPATCH_QUEUE_SERIAL);
    AudioObjectPropertyAddress d = {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &d, onChange, NULL);
    say("running v1.0, mode %d", gMode);
    dispatch_async(gQ, ^{ ledSync("start"); });
    // the kext re-applies the LED after a wake itself; this only retries a failed first call (kext not up yet)
    dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQ);
    dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), 30 * NSEC_PER_SEC, 5 * NSEC_PER_SEC);
    dispatch_source_set_event_handler(tm, ^{ if (gLast < 0) ledSync("retry"); });
    dispatch_resume(tm);
    dispatch_main();
}
