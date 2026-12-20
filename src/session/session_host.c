#define _GNU_SOURCE

#include "session/session_host.h"

#include "session/screen_model.h"
#include "session/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include "posix_compat.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHUNK 16384u

/*
 * In Live mode, a backlog the log still holds but larger than this is
 * answered with a keyframe -- the lines missed and the screen now -- rather
 * than every byte, which is Live's "latest first" (project.md sec 5.6). Under
 * it a replay is cheap, a second at worst on a slow mobile link, and keeps
 * every state between; over it the states between are what a bad link
 * cannot afford and Live does not promise.
 */
#define KEYFRAME_BACKLOG 65536u

typedef struct host {
	bssh_output_log_t log;
	int pty;              /* -1 once the program has gone */
	uint16_t cell_width;  /* a cell in pixels, from the last pixels frame; 0 unknown */
	uint16_t cell_height;
	int listener;
	int client;           /* -1 while detached */
	pid_t child;
	int status;

	int hello_due;        /* a new link has not had its first bytes */
	int attached;         /* the client has said where to start */
	int restarted_due;    /* it asked past the end: not the session it knew */
	int hung_up;          /* the user closed it: nobody is coming back */
	int caught_up_due;    /* say so when what the attach asked for has gone */
	uint64_t sent;        /* next offset to send */

	uint8_t in[BSSH_WIRE_FRAME_MAX];
	uint32_t in_used;

	uint8_t out[BSSH_WIRE_FRAME_MAX];
	size_t out_used;
	size_t out_done;

	/* Input the program has not taken yet. Frames wait behind it. */
	uint8_t to_program[BSSH_WIRE_BODY_MAX];
	size_t to_program_used;
	size_t to_program_done;

	/* The screen's answers to questions nobody was watching, for the program:
	 * behind any input part-written, never inside it. */
	uint8_t answers[512];
	size_t answers_used;

	int told_exit;

	/*
	 * The screen as the program has drawn it (sec 5.6's live screen), fed
	 * every byte the log is, attached or not: what a client coming back
	 * will be sent first. NULL when it could not be made, which costs that
	 * and nothing else.
	 */
	bssh_screen_model_t *screen;

	/*
	 * A keyframe in place of a replay (sec 5.6), for a client that asked: the
	 * header, the repaint in parts, history from `history_next` up to
	 * `history_end`, and an empty last part (fill_keyframe).
	 */
	int keyframes;        /* this link's client takes them */
	int keyframe_step;    /* KEYFRAME_* */
	uint64_t history_next;
	uint64_t history_end;   /* the first line pushed after the repaint's offset */
	int renumbered;         /* the header is due again, with `history_next` as it is now */
	int history_lost;
	uint8_t *repaint;
	size_t repaint_len;
	size_t repaint_done;
	uint64_t repaint_offset;
	uint64_t repaint_lines;
} host_t;

enum { KEYFRAME_NONE, KEYFRAME_HEADER, KEYFRAME_REPAINT, KEYFRAME_HISTORY };

static int start_keyframe(host_t *host);

static int64_t now_ms(void) {
	struct timespec at;

	clock_gettime(CLOCK_MONOTONIC, &at);
	return (int64_t)at.tv_sec * 1000 + at.tv_nsec / 1000000;
}

static void set_nonblocking(int fd) {
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static int listen_on(const char *path) {
	struct sockaddr_un address;

	if (strlen(path) >= sizeof(address.sun_path)) return -1;
	const int fd = bssh_socket(AF_UNIX, SOCK_STREAM, BSSH_CLOEXEC);
	if (fd < 0) return -1;

	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	strcpy(address.sun_path, path);

	/* Owner only from the moment it exists: the umask covers the bind. */
	const mode_t mask = umask(0077);
	const int bound = bind(fd, (struct sockaddr *)&address, sizeof(address));
	umask(mask);

	if (bound != 0 || listen(fd, 2) != 0) {
		close(fd);
		return -1;
	}
	set_nonblocking(fd);
	return fd;
}

static void end_keyframe(host_t *host) {
	free(host->repaint);
	host->repaint = NULL;
	host->keyframe_step = KEYFRAME_NONE;
	host->renumbered = 0;
}

static void drop_client(host_t *host) {
	if (host->client >= 0) close(host->client);
	host->keyframes = 0;
	end_keyframe(host);
	host->client = -1;
	host->hello_due = 0;
	host->attached = 0;
	host->in_used = 0;
	host->out_used = 0;
	host->out_done = 0;
}

static void accept_client(host_t *host) {
	const int fd = bssh_accept(host->listener, BSSH_CLOEXEC | BSSH_NONBLOCK);
	if (fd < 0) return;

	/* The socket's mode says the same; this holds if the mode ever does not. */
	uid_t peer;
	if (bssh_peer_uid(fd, &peer) != 0 || peer != geteuid()) {
		close(fd);
		return;
	}

	drop_client(host);
	host->client = fd;
	host->hello_due = 1;
}

static void set_size(host_t *host, uint16_t columns, uint16_t rows) {
	if (host->pty < 0 || !columns || !rows) return;

	struct winsize size;
	memset(&size, 0, sizeof(size));
	size.ws_col = columns;
	size.ws_row = rows;
	size.ws_xpixel = (unsigned short)(columns * host->cell_width > 65535 ? 65535 : columns * host->cell_width);
	size.ws_ypixel = (unsigned short)(rows * host->cell_height > 65535 ? 65535 : rows * host->cell_height);
	ioctl(host->pty, TIOCSWINSZ, &size);

	/* A keyframe on its way goes on from the line it was at, whose number is
	 * another now: the client is told that one by the header, sent again. */
	if (bssh_screen_model_resize_sending(host->screen, rows, columns, &host->history_next, &host->history_end)
	    && host->keyframe_step > KEYFRAME_HEADER)
		host->renumbered = 1;
}

static void flush_to_program(host_t *host) {
	while (host->to_program_done < host->to_program_used) {
		if (host->pty < 0) {
			host->to_program_done = host->to_program_used;
			break;
		}
		const ssize_t wrote = write(host->pty, host->to_program + host->to_program_done,
		                            host->to_program_used - host->to_program_done);
		if (wrote <= 0) return;
		host->to_program_done += (size_t)wrote;
	}
	host->to_program_used = 0;
	host->to_program_done = 0;

	while (host->answers_used && host->pty >= 0) {
		const ssize_t wrote = write(host->pty, host->answers, host->answers_used);
		if (wrote <= 0) return;
		memmove(host->answers, host->answers + wrote, host->answers_used - (size_t)wrote);
		host->answers_used -= (size_t)wrote;
	}
	if (host->pty < 0) host->answers_used = 0;
}

static int handle_frame(host_t *host, const bssh_wire_frame_t *frame) {
	uint64_t offset = 0;
	uint16_t columns = 0;
	uint16_t rows = 0;
	uint8_t mode = 0;

	switch (frame->kind) {
	case BSSH_WIRE_ATTACH:
		if (bssh_wire_read_attach(frame, &offset, &columns, &rows)) return -1;
		host->attached = 1;
		end_keyframe(host);

		/*
		 * An offset this session never reached means the one the client knew
		 * is gone: a reboot, and the attach started this one. Answered with
		 * the output so far and said to be new. Clamped quietly, a client
		 * would take what follows for bytes it has already seen, and the new
		 * shell would stay invisible.
		 */
		host->restarted_due = offset > host->log.end;
		host->sent = host->restarted_due ? host->log.start : offset;
		host->caught_up_due = 1;
		bssh_output_log_ack(&host->log, host->sent);
		set_size(host, columns, rows);

		/* Live, and further behind than a replay is worth: latest first. */
		if (!host->restarted_due && !host->log.faithful && host->sent >= host->log.start
		    && host->log.end - host->sent > KEYFRAME_BACKLOG)
			start_keyframe(host);
		return 0;
	case BSSH_WIRE_KEYFRAMES:
		host->keyframes = 1;
		return 0;
	case BSSH_WIRE_HANGUP:
		host->hung_up = 1;
		if (host->pty >= 0) kill(host->child, SIGHUP);
		return 0;
	case BSSH_WIRE_INPUT:
		memcpy(host->to_program, frame->body, frame->body_len);
		host->to_program_used = frame->body_len;
		host->to_program_done = 0;
		flush_to_program(host);
		return 0;
	case BSSH_WIRE_ACK:
		if (bssh_wire_read_offset(frame, &offset)) return -1;
		bssh_output_log_ack(&host->log, offset);
		return 0;
	case BSSH_WIRE_RESIZE:
		if (bssh_wire_read_resize(frame, &columns, &rows)) return -1;
		set_size(host, columns, rows);
		return 0;
	case BSSH_WIRE_PIXELS:
		/* Kept as a cell's size, for the next resize or attach to use. */
		if (bssh_wire_read_pixels(frame, &columns, &rows)) return -1;
		host->cell_width = columns;
		host->cell_height = rows;
		return 0;
	case BSSH_WIRE_MODE:
		if (bssh_wire_read_mode(frame, &mode)) return -1;
		bssh_output_log_set_faithful(&host->log, mode != BSSH_WIRE_MODE_LIVE);
		return 0;
	default:
		/* A newer client's. The length is why this can be skipped. */
		return 0;
	}
}

static void read_client(host_t *host) {
	/* Full, behind input the program has not taken: 0 here would read as EOF. */
	if (host->in_used == sizeof(host->in)) return;

	const ssize_t got = read(host->client, host->in + host->in_used, sizeof(host->in) - host->in_used);

	if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) {
		drop_client(host);
		return;
	}
	if (got > 0) host->in_used += (uint32_t)got;
}

static void take_frames(host_t *host) {
	/* Input waits behind the screen's answers, which were made first. */
	while (host->client >= 0 && !host->to_program_used && !host->answers_used) {
		bssh_wire_frame_t frame;
		uint32_t used = 0;
		const int taken = bssh_wire_take(host->in, host->in_used, &frame, &used);

		if (taken == 0) return;
		if (taken < 0 || handle_frame(host, &frame) != 0) {
			drop_client(host);
			return;
		}
		memmove(host->in, host->in + used, host->in_used - used);
		host->in_used -= used;
	}
}

/*
 * The peer has gone. What it sent first is still in the socket, and input that
 * reached this far is applied: somebody typed it. Reading ends with EOF, or
 * with a read that brought nothing.
 */
static void drain_and_drop(host_t *host) {
	while (host->client >= 0) {
		const uint32_t before = host->in_used;

		read_client(host);
		if (host->client >= 0 && host->in_used == before) break;
		take_frames(host);
	}
	drop_client(host);
}

/*
 * What the client lacks went past the log: the lines it missed and then the
 * screen, rather than bytes from the oldest held, which would draw on a screen
 * they were not written for. 0 when there is no keyframe to give.
 */
static int start_keyframe(host_t *host) {
	if (!host->keyframes || !host->screen) return 0;

	host->history_lost = !bssh_screen_model_history_after(host->screen, host->sent, &host->history_next);
	host->keyframe_step = KEYFRAME_HEADER;
	return 1;
}

/*
 * Latest first: the header, the screen as it is now in parts, the lines that
 * had gone off the top by then, and an empty last part that moves the
 * client's place. The client draws the screen at once and its history fills
 * in behind it, and a link lost before the last part leaves the client where
 * it was, to be sent the keyframe again.
 */
static void fill_keyframe(host_t *host) {
	if (host->renumbered) {
		host->renumbered = 0;
		host->out_used = bssh_wire_put_keyframe(host->out, sizeof(host->out), host->history_next, 0);
		return;
	}

	if (host->keyframe_step == KEYFRAME_HEADER) {
		/* The screen now, standing for every byte the model has taken. */
		host->repaint_len = bssh_screen_model_repaint(host->screen, NULL, 0);
		host->repaint = malloc(host->repaint_len ? host->repaint_len : 1);
		if (!host->repaint) {
			/* No room to draw it: the bytes still held are the next best. */
			end_keyframe(host);
			host->sent = host->log.start;
			return;
		}
		bssh_screen_model_repaint(host->screen, host->repaint, host->repaint_len);
		host->repaint_done = 0;
		host->repaint_offset = bssh_screen_model_offset(host->screen);
		/* The few bytes the model holds back are never a newline. */
		host->repaint_lines = host->log.end_line;
		/* What follows the repaint's offset comes as output, lines and all. */
		bssh_screen_model_history_after(host->screen, host->repaint_offset, &host->history_end);

		host->out_used = bssh_wire_put_keyframe(host->out, sizeof(host->out), host->history_next,
		                                        host->history_lost);
		host->keyframe_step = KEYFRAME_REPAINT;
		return;
	}

	if (host->keyframe_step == KEYFRAME_REPAINT) {
		size_t taken = 0;
		host->out_used = bssh_wire_put_repaint(host->out, sizeof(host->out), host->repaint_offset,
		                                       host->repaint_lines, 0, host->repaint + host->repaint_done,
		                                       host->repaint_len - host->repaint_done, &taken);
		host->repaint_done += taken;
		if (host->repaint_done == host->repaint_len) host->keyframe_step = KEYFRAME_HISTORY;
		return;
	}

	uint64_t first = 0, count = 0;
	bssh_screen_model_history(host->screen, &first, &count);
	const uint64_t held_to = first + count < host->history_end ? first + count : host->history_end;

	/* Gone past the limit while earlier lines went out: the client says so. */
	if (host->history_next < first) host->history_next = first;
	if (host->history_next < held_to) {
		int continuation = 0;
		const int width = bssh_screen_model_history_line(host->screen, host->history_next, NULL, 0,
		                                                 &continuation);
		bssh_screen_cell_t *cells = width > 0 ? malloc((size_t)width * sizeof(*cells)) : NULL;
		const int have = cells ? bssh_screen_model_history_line(host->screen, host->history_next, cells, width,
		                                                        &continuation)
		                       : 0;
		host->out_used = bssh_wire_put_history(host->out, sizeof(host->out), host->history_next, continuation,
		                                       cells, have > 0 ? have : 0);
		free(cells);
		++host->history_next;
		return;
	}

	size_t taken = 0;
	host->out_used = bssh_wire_put_repaint(host->out, sizeof(host->out), host->repaint_offset,
	                                       host->repaint_lines, 1, NULL, 0, &taken);
	host->sent = host->repaint_offset;
	end_keyframe(host);
}

static void fill_out(host_t *host) {
	if (host->out_used) return;
	if (host->hello_due) {
		host->out_used = bssh_wire_put_hello(host->out, sizeof(host->out));
		host->hello_due = 0;
		return;
	}
	if (!host->attached) return;
	if (host->restarted_due) {
		host->out_used = bssh_wire_put_offset(host->out, sizeof(host->out), BSSH_WIRE_RESTARTED,
		                                      host->sent);
		host->restarted_due = 0;
		return;
	}

	if (host->keyframe_step) {
		fill_keyframe(host);
		return;
	}

	uint8_t chunk[CHUNK];
	size_t len = 0;
	const bssh_output_log_answer_t answer =
	        bssh_output_log_read(&host->log, host->sent, chunk, sizeof(chunk), &len);

	if (answer == BSSH_OUTPUT_LOG_GONE && start_keyframe(host)) {
		fill_keyframe(host);
	} else if (answer == BSSH_OUTPUT_LOG_GONE) {
		host->out_used = bssh_wire_put_lost(host->out, sizeof(host->out), host->log.start,
		                                    host->log.start_line);
		host->sent = host->log.start;
	} else if (answer == BSSH_OUTPUT_LOG_OK) {
		host->out_used = bssh_wire_put_output(host->out, sizeof(host->out), host->sent, chunk, len);
		host->sent += len;
	} else if (host->caught_up_due) {
		host->out_used = bssh_wire_put(host->out, sizeof(host->out), BSSH_WIRE_CAUGHT_UP, NULL, 0);
		host->caught_up_due = 0;
	} else if (host->pty < 0 && !host->told_exit) {
		host->out_used = bssh_wire_put_exited(host->out, sizeof(host->out), host->status);
		host->told_exit = 1;
	}
}

static void write_client(host_t *host) {
	while (host->client >= 0) {
		fill_out(host);
		if (host->out_done == host->out_used) return;

		const ssize_t wrote = send(host->client, host->out + host->out_done,
		                           host->out_used - host->out_done, BSSH_MSG_NOSIGNAL);
		if (wrote < 0) {
			if (errno == EAGAIN || errno == EINTR) return;
			drain_and_drop(host);
			return;
		}
		host->out_done += (size_t)wrote;
		if (host->out_done == host->out_used) {
			host->out_used = 0;
			host->out_done = 0;
		}
	}
}

static size_t log_room(const host_t *host) {
	if (!host->log.faithful) return CHUNK;
	const size_t room = host->log.capacity - (size_t)(host->log.end - host->log.acked);
	return room < CHUNK ? room : CHUNK;
}

static void program_gone(host_t *host) {
	close(host->pty);
	host->pty = -1;

	/*
	 * The pty ending is every slave closed, and a program can do that and live
	 * on. Waiting for it here would hold the session for as long as it runs.
	 */
	for (int tries = 0; tries < 20; ++tries) {
		if (waitpid(host->child, &host->status, WNOHANG) != 0) return;

		const struct timespec pause = { 0, 5 * 1000 * 1000 };
		nanosleep(&pause, NULL);
	}
}

static void read_program(host_t *host) {
	uint8_t chunk[CHUNK];
	const size_t room = log_room(host);

	if (!room) return;
	const ssize_t got = read(host->pty, chunk, room);

	/* EIO is how a pty master says the last slave closed. */
	if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) {
		program_gone(host);
		return;
	}
	if (got > 0) {
		bssh_output_log_append(&host->log, chunk, (size_t)got, (uint64_t)now_ms());

		/*
		 * A client answers only what it receives live, after the host has
		 * said it has caught up: what is read now reaches it then only if it
		 * is attached and caught up already. Anything else -- nobody there,
		 * or bytes that will arrive as backlog -- the screen answers here.
		 */
		const int watched = host->client >= 0 && host->attached && !host->caught_up_due;
		bssh_screen_model_set_answering(host->screen, !watched);
		bssh_screen_model_feed(host->screen, chunk, (size_t)got);
		host->answers_used += bssh_screen_model_take_answers(host->screen, host->answers + host->answers_used,
		                                                     sizeof(host->answers) - host->answers_used);
		if (host->answers_used) flush_to_program(host);
	}
}

int bssh_session_host_run(const bssh_session_host_options_t *options) {
	/* Static would do for one host a process; the heap keeps the stack small. */
	host_t *host = calloc(1, sizeof(*host));
	if (!host) return -1;

	host->client = -1;
	if (bssh_output_log_init(&host->log, options->log_bytes, options->log_capacity,
	                         options->log_marks, options->log_marks_capacity) != 0) {
		free(host);
		return -1;
	}

	host->listener = listen_on(options->socket_path);
	if (host->listener < 0) {
		free(host);
		return -1;
	}

	host->child = forkpty(&host->pty, NULL, NULL, NULL);
	if (host->child < 0) {
		close(host->listener);
		unlink(options->socket_path);
		free(host);
		return -1;
	}
	if (host->child == 0) {
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		execvp(options->argv[0], options->argv);
		_exit(127);
	}
	set_nonblocking(host->pty);
	/* The size a pty has before anyone says otherwise, as the program
	 * sees it; the first attach sets the real one. */
	host->screen = bssh_screen_model_new(24, 80);

	int64_t linger_until = 0;
	for (;;) {
		if (host->pty < 0 && host->hung_up) break;
		if (host->pty < 0 && !linger_until) linger_until = now_ms() + options->linger_ms;
		if (host->told_exit && !host->out_used) break;
		if (linger_until && now_ms() >= linger_until) break;

		struct pollfd fds[3];
		nfds_t count = 0;

		fds[count].fd = host->listener;
		fds[count++].events = POLLIN;

		int client_at = -1;
		if (host->client >= 0) {
			client_at = (int)count;
			fds[count].fd = host->client;
			fds[count].events = 0;
			if (host->in_used < sizeof(host->in)) fds[count].events |= POLLIN;
			if (host->out_used || host->hello_due || host->caught_up_due || host->keyframe_step
			    || (host->attached && host->sent < host->log.end)
			    || (host->attached && host->pty < 0))
				fds[count].events |= POLLOUT;
			++count;
		}

		int pty_at = -1;
		if (host->pty >= 0) {
			pty_at = (int)count;
			fds[count].fd = host->pty;
			fds[count].events = 0;
			if (log_room(host)) fds[count].events |= POLLIN;
			if (host->to_program_used || host->answers_used) fds[count].events |= POLLOUT;

			/*
			 * Paused: a faithful log with no room. Left in the set, a program
			 * that has gone would wake this loop for ever with POLLHUP nobody
			 * may act on until the client makes room.
			 */
			if (!fds[count].events) fds[count].fd = -1;
			++count;
		}

		const int timeout = linger_until ? (int)(linger_until - now_ms()) : -1;
		if (poll(fds, count, timeout < 0 && linger_until ? 0 : timeout) < 0 && errno != EINTR) break;

		if (fds[0].revents & POLLIN) accept_client(host);

		/* accept_client may have swapped the client this index described. */
		if (client_at >= 0 && fds[client_at].fd == host->client
		    && (fds[client_at].revents & (POLLIN | POLLHUP | POLLERR)))
			read_client(host);

		if (pty_at >= 0 && host->pty >= 0) {
			if (fds[pty_at].revents & POLLOUT) flush_to_program(host);
			if (fds[pty_at].revents & (POLLIN | POLLHUP | POLLERR)) read_program(host);
		}

		take_frames(host);
		write_client(host);
	}

	drop_client(host);
	close(host->listener);
	unlink(options->socket_path);

	if (host->pty >= 0) program_gone(host);
	const int status = host->status;
	bssh_screen_model_free(host->screen);
	free(host);
	return status;
}
