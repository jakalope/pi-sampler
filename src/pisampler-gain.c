/* pisampler-gain: a stereo gain stage between the sound engine and the DAC.
 *
 * JACK client "pisampler-out" with ports in_1/in_2 -> out_1/out_2. The gain is
 * a plain number written as a line of text to the FIFO given as argv[1]
 * (e.g. "1.5\n"); changes are ramped over one audio period so they never click.
 * It also reshapes key velocity: MIDI arriving on midi_in leaves on midi_out
 * with note-on velocities passed through a curve. PISAMPLER_VELOCITY_MID says
 * what a medium press (64) becomes; 64 leaves velocity untouched, higher values
 * make medium playing sound nearly as strong as the hardest press.
 * The output passes a limiter with a ceiling of -1 dB, so many loud notes
 * together are turned down for a moment instead of clipping at the DAC.
 * A line "pedal switch" on the FIFO makes the sustain pedal (CC 64) come out
 * as one clean press and one release, for engines that use it as a switch;
 * "pedal pass" restores the piano's own values.
 * Both run inside the JACK graph, so they add no latency.
 *
 * Build: gcc -O2 -o pisampler-gain pisampler-gain.c -ljack -lm -lpthread
 */
#include <fcntl.h>
#include <jack/jack.h>
#include <jack/midiport.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static jack_port_t *in[2], *out[2], *midi_in, *midi_out;
static unsigned char curve[128];
#define CEILING 0.891f              /* -1 dB below full scale */
static float limit_env = 1.0f, limit_release = 0.0001f;
static _Atomic float limit_lowest = 1.0f;   /* deepest reduction since last report */
static _Atomic int limit_periods;           /* audio periods in which it worked */
static _Atomic int pedal_switch;   /* 1: sustain pedal is reduced to on/off edges */
static int pedal_down;
static _Atomic float target = 1.0f;
static float current = 1.0f;

static int process(jack_nframes_t n, void *arg)
{
    (void)arg;
    const float goal = atomic_load(&target);
    const float step = n ? (goal - current) / (float)n : 0.0f;
    const float *i0 = jack_port_get_buffer(in[0], n), *i1 = jack_port_get_buffer(in[1], n);
    float *o0 = jack_port_get_buffer(out[0], n), *o1 = jack_port_get_buffer(out[1], n);
    float g = current, e = limit_env, lowest = 1.0f;
    for (jack_nframes_t k = 0; k < n; k++) {
        g += step;
        const float l = i0[k] * g, r = i1[k] * g;
        const float a = fabsf(l), b = fabsf(r), peak = a > b ? a : b;
        /* Limiter: the moment a sample would pass the ceiling the level is
         * pulled down just enough (no look-ahead, so no delay), then let back
         * up slowly so a loud chord is turned down rather than distorted. */
        const float need = peak > CEILING ? CEILING / peak : 1.0f;
        if (need < e)
            e = need;
        else
            e += (1.0f - e) * limit_release;
        if (e < lowest)
            lowest = e;
        o0[k] = l * e;
        o1[k] = r * e;
    }
    current = goal;
    limit_env = e;
    if (lowest < 0.999f) {
        if (lowest < atomic_load(&limit_lowest))
            atomic_store(&limit_lowest, lowest);
        atomic_fetch_add(&limit_periods, 1);
    }

    void *mi = jack_port_get_buffer(midi_in, n), *mo = jack_port_get_buffer(midi_out, n);
    jack_midi_clear_buffer(mo);
    const jack_nframes_t events = jack_midi_get_event_count(mi);
    for (jack_nframes_t k = 0; k < events; k++) {
        jack_midi_event_t ev;
        if (jack_midi_event_get(&ev, mi, k) != 0)
            continue;
        int pedal = -1;
        if (ev.size == 3 && (ev.buffer[0] & 0xF0) == 0xB0 && ev.buffer[1] == 64
            && atomic_load(&pedal_switch)) {
            pedal = ev.buffer[2] >= 64;
            if (pedal == pedal_down)
                continue;                /* still on the same side: nothing new */
            pedal_down = pedal;
        }
        jack_midi_data_t *d = jack_midi_event_reserve(mo, ev.time, ev.size);
        if (!d)
            break;                       /* output buffer full */
        for (size_t b = 0; b < ev.size; b++)
            d[b] = ev.buffer[b];
        if (ev.size == 3 && (d[0] & 0xF0) == 0x90)   /* note-on; velocity 0 stays note-off */
            d[2] = curve[d[2] & 0x7F];
        if (pedal >= 0)
            d[2] = pedal ? 127 : 0;
    }
    return 0;
}

/* Says in the log when the limiter had to work, so clipping complaints can be checked. */
static void *report(void *arg)
{
    (void)arg;
    for (;;) {
        sleep(5);
        const int periods = atomic_exchange(&limit_periods, 0);
        const float lowest = atomic_exchange(&limit_lowest, 1.0f);
        if (periods > 0) {
            printf("limiter: held peaks down by up to %.1f dB (%d periods in 5 s)\n",
                   -20.0 * log10(lowest > 1e-6f ? lowest : 1e-6f), periods);
            fflush(stdout);
        }
    }
    return NULL;
}

static void on_shutdown(void *arg)
{
    (void)arg;
    _exit(1);                    /* JACK went away: let systemd restart us */
}

int main(int argc, char **argv)
{
    const char *fifo = argc > 1 ? argv[1] : "/run/pisampler/gain";
    jack_client_t *c = jack_client_open("pisampler-out", JackNoStartServer, NULL);
    if (!c) {
        fprintf(stderr, "pisampler-gain: JACK is not running\n");
        return 1;
    }
    in[0] = jack_port_register(c, "in_1", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
    in[1] = jack_port_register(c, "in_2", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
    out[0] = jack_port_register(c, "out_1", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    out[1] = jack_port_register(c, "out_2", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    midi_in = jack_port_register(c, "midi_in", JACK_DEFAULT_MIDI_TYPE, JackPortIsInput, 0);
    midi_out = jack_port_register(c, "midi_out", JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);

    /* out = 127 * (in/127)^gamma, with gamma chosen so that 64 maps to "mid" */
    const char *env = getenv("PISAMPLER_VELOCITY_MID");
    double mid = env && *env ? atof(env) : 64.0;
    if (mid < 1.0 || mid > 126.0)
        mid = 64.0;
    const double gamma = log(mid / 127.0) / log(64.0 / 127.0);
    for (int v = 1; v < 128; v++) {
        long o = lround(127.0 * pow(v / 127.0, gamma));
        curve[v] = (unsigned char)(o < 1 ? 1 : o > 127 ? 127 : o);
    }
    printf("velocity: 64 -> %d (gamma %.3f)\n", curve[64], gamma);
    fflush(stdout);

    /* release: back to 63% of full level in 0.25 s */
    limit_release = 1.0f - expf(-1.0f / (0.25f * (float)jack_get_sample_rate(c)));
    pthread_t reporter;
    pthread_create(&reporter, NULL, report, NULL);

    jack_set_process_callback(c, process, NULL);
    jack_on_shutdown(c, on_shutdown, NULL);
    if (!in[0] || !in[1] || !out[0] || !out[1] || !midi_in || !midi_out || jack_activate(c)) {
        fprintf(stderr, "pisampler-gain: cannot set up JACK ports\n");
        return 1;
    }

    unlink(fifo);
    if (mkfifo(fifo, 0660) != 0) {
        perror("pisampler-gain: mkfifo");
        return 1;
    }
    int fd = open(fifo, O_RDWR);         /* read+write: never sees end-of-file */
    FILE *f = fd >= 0 ? fdopen(fd, "r") : NULL;
    if (!f) {
        perror("pisampler-gain: open fifo");
        return 1;
    }
    char line[64];
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "pedal ", 6) == 0) {
            atomic_store(&pedal_switch, strncmp(line + 6, "switch", 6) == 0);
            printf("pedal %s\n", atomic_load(&pedal_switch) ? "switch" : "pass");
            fflush(stdout);
            continue;
        }
        float g = strtof(line, NULL);
        if (g >= 0.0f && g <= 32.0f) {   /* up to +30 dB */
            atomic_store(&target, g);
            printf("gain %.3f\n", g);
            fflush(stdout);
        }
    }
    return 0;
}
