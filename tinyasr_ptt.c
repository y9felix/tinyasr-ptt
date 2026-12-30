#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tinyasr.h"
#include "tinylid.h"

#define SAMPLE_RATE     16000
#define MIN_SAMPLES     4000
#define PREROLL_SAMPLES ((SAMPLE_RATE * 4) / 10)
#define MAX_SAMPLES     (SAMPLE_RATE * 60)
#define MAX_DEVS        16
#define OSD_SOCK_FMT    "/run/user/%u/osd.sock"
#define READ_BYTES      16384

struct pcm_buf {
	float *data;
	size_t len;
	size_t cap;
};

struct text_buf {
	char *data;
	size_t len;
	size_t cap;
};

struct ptt_state {
	tinyasr_models *asr;
	TinylidModel *lid;
	const char *source;
	const char *langs;
	char *context;
	int rec_fd;
	int osd_fd;
	struct sockaddr_un osd_addr;
	pid_t rec_pid;
	struct pcm_buf pcm;
	float preroll[PREROLL_SAMPLES];
	size_t preroll_pos;
	size_t preroll_len;
	unsigned char leftover[sizeof(float)];
	size_t leftover_len;
	int recording;
	int ctrl_down;
	int verbose;
	char last_lang[32];
};

static volatile sig_atomic_t stopping = 0;

static void
on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static int
has_trigger_key(int fd)
{
	unsigned long ev_bits[(EV_MAX + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long))];
	unsigned long key_bits[(KEY_MAX + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long))];

	memset(ev_bits, 0, sizeof(ev_bits));
	memset(key_bits, 0, sizeof(key_bits));
	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
		return 0;
	if (!(ev_bits[EV_KEY / (8 * sizeof(unsigned long))] & (1UL << (EV_KEY % (8 * sizeof(unsigned long))))))
		return 0;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
		return 0;
	return (key_bits[KEY_LEFTMETA / (8 * sizeof(unsigned long))] & (1UL << (KEY_LEFTMETA % (8 * sizeof(unsigned long))))) != 0;
}

static size_t
open_keyboards(int *fds, size_t max_fds)
{
	DIR *dir;
	struct dirent *ent;
	char path[PATH_MAX];
	size_t n = 0;
	int fd;

	if (!(dir = opendir("/dev/input")))
		return 0;
	while ((ent = readdir(dir)) && n < max_fds) {
		if (strncmp(ent->d_name, "event", 5) != 0)
			continue;
		if (snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name) >= (int)sizeof(path))
			continue;
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
			continue;
		if (!has_trigger_key(fd)) {
			close(fd);
			continue;
		}
		fds[n++] = fd;
	}
	closedir(dir);
	return n;
}

static uint8_t *
read_entire_file(const char *path, size_t *out_len)
{
	FILE *fp;
	uint8_t *buf = NULL;
	long sz;

	if (!(fp = fopen(path, "rb")))
		return NULL;
	if (fseek(fp, 0, SEEK_END) < 0)
		goto close_file;
	if ((sz = ftell(fp)) < 0)
		goto close_file;
	if (fseek(fp, 0, SEEK_SET) < 0)
		goto close_file;
	if (!(buf = malloc((size_t)sz)))
		goto close_file;
	if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
		free(buf);
		buf = NULL;
		goto close_file;
	}
	*out_len = (size_t)sz;
close_file:
	fclose(fp);
	return buf;
}

static void
preroll_push(struct ptt_state *st, const float *samples, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		st->preroll[st->preroll_pos] = samples[i];
		st->preroll_pos = (st->preroll_pos + 1) % PREROLL_SAMPLES;
		if (st->preroll_len < PREROLL_SAMPLES)
			st->preroll_len++;
	}
}

static int
pcm_load_preroll(struct ptt_state *st)
{
	size_t start;
	size_t first;
	float *new_data;

	st->pcm.len = 0;
	if (st->preroll_len == 0)
		return 0;
	if (st->pcm.cap < SAMPLE_RATE * 4) {
		if (!(new_data = reallocarray(st->pcm.data, SAMPLE_RATE * 4, sizeof(*st->pcm.data))))
			return -1;
		st->pcm.data = new_data;
		st->pcm.cap = SAMPLE_RATE * 4;
	}
	start = (st->preroll_pos + PREROLL_SAMPLES - st->preroll_len) % PREROLL_SAMPLES;
	first = PREROLL_SAMPLES - start;
	if (first > st->preroll_len)
		first = st->preroll_len;
	memcpy(st->pcm.data, st->preroll + start, first * sizeof(float));
	if (st->preroll_len > first)
		memcpy(st->pcm.data + first, st->preroll, (st->preroll_len - first) * sizeof(float));
	st->pcm.len = st->preroll_len;
	return 0;
}

static int
pcm_append_samples(struct pcm_buf *pcm, const float *in, size_t samples)
{
	size_t new_cap;
	float *new_data;

	if (pcm->len >= MAX_SAMPLES || samples == 0)
		return 0;
	if (samples > MAX_SAMPLES - pcm->len)
		samples = MAX_SAMPLES - pcm->len;
	if (pcm->len + samples > pcm->cap) {
		new_cap = pcm->cap ? pcm->cap * 2 : SAMPLE_RATE * 4;
		while (new_cap < pcm->len + samples)
			new_cap *= 2;
		if (new_cap > MAX_SAMPLES)
			new_cap = MAX_SAMPLES;
		if (!(new_data = reallocarray(pcm->data, new_cap, sizeof(*pcm->data))))
			return -1;
		pcm->data = new_data;
		pcm->cap = new_cap;
	}
	memcpy(pcm->data + pcm->len, in, samples * sizeof(float));
	pcm->len += samples;
	return 0;
}

static int
feed_audio_bytes(struct ptt_state *st, const unsigned char *in, size_t n)
{
	unsigned char tmp[READ_BYTES + sizeof(float)];
	float samples[(READ_BYTES + sizeof(float)) / sizeof(float)];
	size_t total;
	size_t count;

	total = st->leftover_len + n;
	if (total < sizeof(float)) {
		memcpy(st->leftover + st->leftover_len, in, n);
		st->leftover_len = total;
		return 0;
	}
	memcpy(tmp, st->leftover, st->leftover_len);
	memcpy(tmp + st->leftover_len, in, n);
	count = total / sizeof(float);
	st->leftover_len = total % sizeof(float);
	if (st->leftover_len > 0)
		memcpy(st->leftover, tmp + count * sizeof(float), st->leftover_len);
	memcpy(samples, tmp, count * sizeof(float));
	if (st->recording)
		return pcm_append_samples(&st->pcm, samples, count);
	preroll_push(st, samples, count);
	return 0;
}

static int
text_push_byte(struct text_buf *tb, char c)
{
	size_t new_cap;
	char *new_data;

	if (tb->len + 2 > tb->cap) {
		new_cap = tb->cap ? tb->cap * 2 : 256;
		if (!(new_data = realloc(tb->data, new_cap)))
			return -1;
		tb->data = new_data;
		tb->cap = new_cap;
	}
	tb->data[tb->len++] = c;
	tb->data[tb->len] = '\0';
	return 0;
}

static int
text_push_utf8(struct text_buf *tb, unsigned int cp)
{
	if (cp < 0x80)
		return text_push_byte(tb, (char)cp);
	if (cp < 0x800) {
		if (text_push_byte(tb, (char)(0xc0 | (cp >> 6))) < 0)
			return -1;
		return text_push_byte(tb, (char)(0x80 | (cp & 0x3f)));
	}
	if (cp < 0x10000) {
		if (text_push_byte(tb, (char)(0xe0 | (cp >> 12))) < 0)
			return -1;
		if (text_push_byte(tb, (char)(0x80 | ((cp >> 6) & 0x3f))) < 0)
			return -1;
		return text_push_byte(tb, (char)(0x80 | (cp & 0x3f)));
	}
	if (text_push_byte(tb, (char)(0xf0 | (cp >> 18))) < 0)
		return -1;
	if (text_push_byte(tb, (char)(0x80 | ((cp >> 12) & 0x3f))) < 0)
		return -1;
	if (text_push_byte(tb, (char)(0x80 | ((cp >> 6) & 0x3f))) < 0)
		return -1;
	return text_push_byte(tb, (char)(0x80 | (cp & 0x3f)));
}

static int
hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int
parse_json_hex4(const char *p, unsigned int *out)
{
	unsigned int v = 0;
	int i, d;

	for (i = 0; i < 4; i++) {
		if ((d = hex_val(p[i])) < 0)
			return -1;
		v = (v << 4) | (unsigned int)d;
	}
	*out = v;
	return 0;
}

static const char *
append_escaped(struct text_buf *tb, const char *p)
{
	unsigned int cp;

	if (*p == 'u' && parse_json_hex4(p + 1, &cp) == 0) {
		if (text_push_utf8(tb, cp) < 0)
			return NULL;
		return p + 5;
	}
	if (*p == 'n')
		cp = '\n';
	else if (*p == 't')
		cp = '\t';
	else
		cp = (unsigned char)*p;
	if (text_push_byte(tb, (char)cp) < 0)
		return NULL;
	return p + 1;
}

static const char *
append_json_string(struct text_buf *tb, const char *p)
{
	while (*p != '\0' && *p != '"') {
		if (*p == '\\' && p[1] != '\0') {
			if (!(p = append_escaped(tb, p + 1)))
				return NULL;
			continue;
		}
		if (text_push_byte(tb, *p) < 0)
			return NULL;
		p++;
	}
	if (*p == '"')
		p++;
	return p;
}

static void
extract_texts(struct text_buf *tb, const char *json)
{
	const char *p = json;
	size_t before;

	while ((p = strstr(p, "\"text\""))) {
		p += 6;
		while (*p == ' ' || *p == '\t' || *p == ':')
			p++;
		if (*p != '"')
			continue;
		p++;
		before = tb->len;
		if (before > 0 && tb->data[before - 1] != ' ' && *p != '\0' && *p != '"')
			text_push_byte(tb, ' ');
		if (!(p = append_json_string(tb, p)))
			return;
	}
}

static int
spawn_recorder(struct ptt_state *st)
{
	int fds[2];
	pid_t pid;
	int flags;

	if (pipe2(fds, O_CLOEXEC) < 0)
		return -1;
	if ((pid = fork()) < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		execlp("pw-record", "pw-record", "--raw", "--format=f32", "--rate=16000", "--channels=1", "--latency", "20ms", "--target", st->source, "-", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	flags = fcntl(fds[0], F_GETFL, 0);
	if (flags >= 0)
		fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
	st->rec_fd = fds[0];
	st->rec_pid = pid;
	st->leftover_len = 0;
	st->preroll_pos = 0;
	st->preroll_len = 0;
	return 0;
}

static void
drain_recorder(struct ptt_state *st)
{
	unsigned char buf[READ_BYTES];
	ssize_t n;

	if (st->rec_fd < 0)
		return;
	for (;;) {
		n = read(st->rec_fd, buf, sizeof(buf));
		if (n > 0) {
			feed_audio_bytes(st, buf, (size_t)n);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		close(st->rec_fd);
		st->rec_fd = -1;
		break;
	}
}

static void
stop_recorder(struct ptt_state *st)
{
	if (st->rec_pid > 0)
		kill(st->rec_pid, SIGTERM);
	if (st->rec_fd >= 0) {
		close(st->rec_fd);
		st->rec_fd = -1;
	}
	if (st->rec_pid > 0) {
		while (waitpid(st->rec_pid, NULL, 0) < 0 && errno == EINTR)
			continue;
		st->rec_pid = -1;
	}
}

static unsigned int
lower_cp(unsigned int cp)
{
	if (cp >= 'A' && cp <= 'Z')
		return cp + 32;
	if (cp >= 0x0410 && cp <= 0x042f)
		return cp + 0x20;
	if (cp == 0x0401 || cp == 0x0451)
		return 0x0435;
	return cp;
}

static int
is_punct_cp(unsigned int cp)
{
	if (cp == '-' || cp == 0x2013 || cp == 0x2014 || cp == '\'' || cp == 0x2019 || cp == '?' || cp == ',' || cp == '.')
		return 0;
	if (cp < 0x80)
		return ispunct((int)cp);
	if (cp >= 0x00a1 && cp <= 0x00bf)
		return 1;
	if (cp >= 0x2000 && cp <= 0x206f)
		return 1;
	return 0;
}

static size_t
decode_utf8(const char *s, unsigned int *out)
{
	const unsigned char *u = (const unsigned char *)s;

	if (u[0] < 0x80) {
		*out = u[0];
		return 1;
	}
	if ((u[0] & 0xe0) == 0xc0 && (u[1] & 0xc0) == 0x80) {
		*out = ((unsigned int)(u[0] & 0x1f) << 6) | (u[1] & 0x3f);
		return 2;
	}
	if ((u[0] & 0xf0) == 0xe0 && (u[1] & 0xc0) == 0x80 && (u[2] & 0xc0) == 0x80) {
		*out = ((unsigned int)(u[0] & 0x0f) << 12) | ((unsigned int)(u[1] & 0x3f) << 6) | (u[2] & 0x3f);
		return 3;
	}
	if ((u[0] & 0xf8) == 0xf0 && (u[1] & 0xc0) == 0x80 && (u[2] & 0xc0) == 0x80 && (u[3] & 0xc0) == 0x80) {
		*out = ((unsigned int)(u[0] & 0x07) << 18) | ((unsigned int)(u[1] & 0x3f) << 12) | ((unsigned int)(u[2] & 0x3f) << 6) | (u[3] & 0x3f);
		return 4;
	}
	*out = u[0];
	return 1;
}

static void
normalize_text(struct text_buf *out, const char *in)
{
	const char *p = in;
	unsigned int cp;
	size_t step;
	int pending_space = 0;

	while (*p != '\0') {
		step = decode_utf8(p, &cp);
		p += step;
		if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x00a0) {
			if (out->len > 0)
				pending_space = 1;
			continue;
		}
		if (is_punct_cp(cp))
			continue;
		if (pending_space) {
			text_push_byte(out, ' ');
			pending_space = 0;
		}
		text_push_utf8(out, lower_cp(cp));
	}
	while (out->len > 0 && (out->data[out->len - 1] == '.' || out->data[out->len - 1] == ' '))
		out->data[--out->len] = '\0';
}

static void
type_text(const char *text)
{
	pid_t pid;

	if ((pid = fork()) < 0) {
		warn("fork");
		return;
	}
	if (pid == 0) {
		execlp("wtype", "wtype", "--", text, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		continue;
}

static void
transcribe_and_paste(struct ptt_state *st)
{
	struct tinyasr_file *af;
	struct text_buf tb;
	const char *chunk;
	float tail_pad[SAMPLE_RATE / 4];
	char lang[32];
	char errbuf[512];
	float prob = 0.0f;
	int lid_rc;

	if (st->pcm.len < MIN_SAMPLES) {
		if (st->verbose)
			fprintf(stderr, "too short (%zu samples)\n", st->pcm.len);
		return;
	}
	memset(lang, 0, sizeof(lang));
	if (st->lid) {
		lid_rc = tinylid_detect(st->lid, st->pcm.data, st->pcm.len, st->langs, lang, sizeof(lang), &prob);
		if (lid_rc == 1 && (st->pcm.len >= (SAMPLE_RATE * 3) / 2 || prob >= 0.70f))
			strcpy(st->last_lang, lang);
		else
			strcpy(lang, st->last_lang);
	} else {
		strcpy(lang, st->last_lang);
	}
	if (st->verbose)
		fprintf(stderr, "samples=%zu lang=%s p=%.2f\n", st->pcm.len, lang, prob);
	if (!(af = tinyasr_file_new(st->asr, lang, 8, errbuf, sizeof(errbuf)))) {
		warnx("tinyasr_file_new: %s", errbuf);
		return;
	}
	if (st->context && st->context[0] != '\0')
		tinyasr_file_set_context(af, st->context, NULL, NULL, 2.0f);
	memset(&tb, 0, sizeof(tb));
	memset(tail_pad, 0, sizeof(tail_pad));
	tinyasr_file_push(af, st->pcm.data, st->pcm.len);
	tinyasr_file_push(af, tail_pad, SAMPLE_RATE / 4);
	tinyasr_file_finish(af);
	while ((chunk = tinyasr_file_next(af)))
		extract_texts(&tb, chunk);
	tinyasr_file_free(af);
	if (tb.data && tb.len > 0) {
		struct text_buf clean;

		memset(&clean, 0, sizeof(clean));
		normalize_text(&clean, tb.data);
		if (clean.data && clean.len > 0) {
			text_push_byte(&clean, ' ');
			if (st->verbose)
				fprintf(stderr, "text: %s\n", clean.data);
			type_text(clean.data);
		}
		free(clean.data);
	}
	free(tb.data);
}

static void
usage(void)
{
	fprintf(stderr, "usage: %s [-v] [-c context] [-d vad] [-i lid] [-l langs] [-m model] [-s source]\n", program_invocation_short_name);
	exit(1);
}

static void
init_default_path(char *dst, size_t dst_len, const char *home, const char *name)
{
	if (snprintf(dst, dst_len, "%s/.local/share/tinyasr/%s", home, name) >= (int)dst_len)
		errx(1, "path too long: %s", name);
}

static void
init_osd(struct ptt_state *st)
{
	int len;

	st->osd_fd = -1;
	memset(&st->osd_addr, 0, sizeof(st->osd_addr));
	st->osd_addr.sun_family = AF_UNIX;
	len = snprintf(st->osd_addr.sun_path, sizeof(st->osd_addr.sun_path), OSD_SOCK_FMT, (unsigned int)getuid());
	if (len < 0 || (size_t)len >= sizeof(st->osd_addr.sun_path))
		return;
	st->osd_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
}

static void
notify_osd(const struct ptt_state *st, int active)
{
	const char *msg;

	if (st->osd_fd < 0)
		return;
	msg = active ? "mic 1" : "mic 0";
	(void)sendto(st->osd_fd, msg, strlen(msg), MSG_DONTWAIT | MSG_NOSIGNAL, (const struct sockaddr *)&st->osd_addr, sizeof(st->osd_addr));
}

static void
handle_kbd_event(struct ptt_state *st, const struct input_event *ev)
{
	if (ev->type != EV_KEY)
		return;
	if (ev->code == KEY_LEFTCTRL || ev->code == KEY_RIGHTCTRL) {
		if (ev->value == 1)
			st->ctrl_down++;
		else if (ev->value == 0 && st->ctrl_down > 0)
			st->ctrl_down--;
		return;
	}
	if (ev->code != KEY_LEFTMETA)
		return;
	if (ev->value == 1 && !st->recording && st->ctrl_down == 0) {
		drain_recorder(st);
		if (pcm_load_preroll(st) < 0)
			warn("pcm_load_preroll");
		st->recording = 1;
		notify_osd(st, 1);
		if (st->verbose)
			fprintf(stderr, "recording\n");
	} else if (ev->value == 0 && st->recording) {
		drain_recorder(st);
		st->recording = 0;
		notify_osd(st, 0);
		transcribe_and_paste(st);
		st->preroll_pos = 0;
		st->preroll_len = 0;
	}
}

static void
load_models(struct ptt_state *st, const char *asr_path, const char *vad_path, const char *lid_path)
{
	char errbuf[512];
	uint8_t *vad_buf;
	uint8_t *lid_buf;
	size_t vad_len = 0;
	size_t lid_len = 0;

	if (!(st->asr = tinyasr_load_file(asr_path, vad_path, errbuf, sizeof(errbuf))))
		errx(1, "tinyasr_load_file: %s", errbuf);
	tinyasr_set_threads(st->asr, 4);
	lid_buf = read_entire_file(lid_path, &lid_len);
	vad_buf = read_entire_file(vad_path, &vad_len);
	if (lid_buf && vad_buf) {
		if ((st->lid = tinylid_load(lid_buf, lid_len))) {
			tinylid_set_vad(st->lid, vad_buf, vad_len);
			tinylid_set_threads(st->lid, 4);
		}
	}
	free(lid_buf);
	free(vad_buf);
}

static int
read_kbd_events(struct ptt_state *st, int fd)
{
	struct input_event ev;
	ssize_t n;

	for (;;) {
		n = read(fd, &ev, sizeof(ev));
		if (n == (ssize_t)sizeof(ev)) {
			handle_kbd_event(st, &ev);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return 0;
		return -1;
	}
}

static void
run_loop(struct ptt_state *st, int *kbd_fds, size_t *nkbd_ptr)
{
	struct pollfd pfds[MAX_DEVS + 1];
	size_t nkbd = *nkbd_ptr;
	size_t i, j;
	int rc;
	int timeout_ms;

	if (spawn_recorder(st) < 0)
		warn("spawn_recorder");
	while (!stopping) {
		for (i = 0; i < nkbd; i++) {
			pfds[i].fd = kbd_fds[i];
			pfds[i].events = POLLIN;
		}
		timeout_ms = (nkbd == 0) ? 1000 : -1;
		if (st->rec_fd >= 0) {
			pfds[nkbd].fd = st->rec_fd;
			pfds[nkbd].events = POLLIN;
		} else {
			timeout_ms = 1000;
		}
		rc = poll(pfds, nkbd + (st->rec_fd >= 0 ? 1 : 0), timeout_ms);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (rc == 0) {
			if (st->rec_fd < 0) {
				stop_recorder(st);
				if (spawn_recorder(st) < 0)
					warn("spawn_recorder");
			}
			if (nkbd == 0)
				nkbd = open_keyboards(kbd_fds, MAX_DEVS);
			continue;
		}
		if (st->rec_fd >= 0 && (pfds[nkbd].revents & (POLLIN | POLLHUP | POLLERR)))
			drain_recorder(st);
		for (i = 0; i < nkbd; i++) {
			if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
				close(kbd_fds[i]);
				kbd_fds[i] = -1;
				continue;
			}
			if ((pfds[i].revents & POLLIN) && read_kbd_events(st, kbd_fds[i]) < 0) {
				close(kbd_fds[i]);
				kbd_fds[i] = -1;
			}
		}
		for (i = 0, j = 0; i < nkbd; i++) {
			if (kbd_fds[i] >= 0)
				kbd_fds[j++] = kbd_fds[i];
		}
		nkbd = j;
	}
	*nkbd_ptr = nkbd;
}

int
main(int argc, char **argv)
{
	char def_asr[PATH_MAX];
	char def_vad[PATH_MAX];
	char def_lid[PATH_MAX];
	char def_ctx[PATH_MAX];
	const char *home, *asr_path, *vad_path, *lid_path, *ctx_path;
	uint8_t *ctx_raw;
	size_t ctx_len = 0;
	int kbd_fds[MAX_DEVS];
	struct ptt_state st;
	size_t nkbd, i;
	int opt;

	if (!(home = getenv("HOME")))
		errx(1, "HOME not set");
	init_default_path(def_asr, sizeof(def_asr), home, "en-ru-uk.tzf");
	init_default_path(def_vad, sizeof(def_vad), home, "silero_vad.onnx");
	init_default_path(def_lid, sizeof(def_lid), home, "tinylid.bin");
	if (snprintf(def_ctx, sizeof(def_ctx), "%s/.config/tinyasr-ptt/hotwords.txt", home) >= (int)sizeof(def_ctx))
		errx(1, "path too long: hotwords.txt");
	asr_path = def_asr;
	vad_path = def_vad;
	lid_path = def_lid;
	ctx_path = def_ctx;
	memset(&st, 0, sizeof(st));
	st.source = "mic-eq-source";
	st.langs = "en,ru";
	strcpy(st.last_lang, "en");
	st.rec_fd = -1;
	st.osd_fd = -1;
	st.rec_pid = -1;
	while ((opt = getopt(argc, argv, "c:d:i:l:m:s:v")) >= 0) {
		switch (opt) {
		case 'c':
			ctx_path = optarg;
			break;
		case 'd':
			vad_path = optarg;
			break;
		case 'i':
			lid_path = optarg;
			break;
		case 'l':
			st.langs = optarg;
			break;
		case 'm':
			asr_path = optarg;
			break;
		case 's':
			st.source = optarg;
			break;
		case 'v':
			st.verbose = 1;
			break;
		default:
			usage();
		}
	}
	load_models(&st, asr_path, vad_path, lid_path);
	if ((ctx_raw = read_entire_file(ctx_path, &ctx_len))) {
		if ((st.context = malloc(ctx_len + 1))) {
			memcpy(st.context, ctx_raw, ctx_len);
			st.context[ctx_len] = '\0';
		}
		free(ctx_raw);
	}
	init_osd(&st);
	if ((nkbd = open_keyboards(kbd_fds, MAX_DEVS)) == 0)
		errx(1, "no keyboard with KEY_LEFTMETA found in /dev/input");
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (st.verbose)
		fprintf(stderr, "ready (%zu kbd, source=%s, langs=%s)\n", nkbd, st.source, st.langs);
	run_loop(&st, kbd_fds, &nkbd);
	if (st.recording)
		notify_osd(&st, 0);
	if (st.osd_fd >= 0)
		close(st.osd_fd);
	stop_recorder(&st);
	for (i = 0; i < nkbd; i++)
		close(kbd_fds[i]);
	free(st.context);
	free(st.pcm.data);
	tinylid_free(st.lid);
	tinyasr_free(st.asr);
	return 0;
}
