#define _POSIX_C_SOURCE 200809L

#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>
#else
#include <amqp.h>
#include <amqp_tcp_socket.h>
#endif

#define QUEUE_TASKS   "tasks"
#define QUEUE_RESULTS "results"

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig)
{
	(void)sig;
	g_running = 0;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int is_prime(uint64_t n)
{
	if (n < 2)
		return 0;
	if (n == 2 || n == 3)
		return 1;
	if (n % 2 == 0 || n % 3 == 0)
		return 0;
	for (uint64_t i = 5; i * i <= n; i += 6) {
		if (n % i == 0 || n % (i + 2) == 0)
			return 0;
	}
	return 1;
}

static uint64_t count_primes(uint64_t start, uint64_t end)
{
	uint64_t count = 0;
	for (uint64_t n = start; n <= end; n++) {
		if (is_prime(n))
			count++;
	}
	return count;
}

static void amqp_close_clean(amqp_connection_state_t conn)
{
	if (!conn)
		return;
	amqp_channel_close(conn, 1, AMQP_REPLY_SUCCESS);
	amqp_connection_close(conn, AMQP_REPLY_SUCCESS);
	amqp_destroy_connection(conn);
}

static amqp_connection_state_t amqp_connect_setup(const char *host, int port,
						  const char *user,
						  const char *pass)
{
	amqp_connection_state_t conn = amqp_new_connection();
	if (!conn)
		return NULL;

	amqp_socket_t *sock = amqp_tcp_socket_new(conn);
	if (!sock || amqp_socket_open(sock, host, port) != AMQP_STATUS_OK) {
		amqp_destroy_connection(conn);
		return NULL;
	}

	amqp_rpc_reply_t r = amqp_login(conn, "/", 0, 131072, 0,
					AMQP_SASL_METHOD_PLAIN, user, pass);
	if (r.reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_destroy_connection(conn);
		return NULL;
	}

	amqp_channel_open(conn, 1);
	if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_close_clean(conn);
		return NULL;
	}

	amqp_queue_declare(conn, 1, amqp_cstring_bytes(QUEUE_TASKS), 0, 1, 0, 0,
			   amqp_empty_table);
	if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_close_clean(conn);
		return NULL;
	}

	amqp_queue_declare(conn, 1, amqp_cstring_bytes(QUEUE_RESULTS), 0, 1, 0,
			   0, amqp_empty_table);
	if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_close_clean(conn);
		return NULL;
	}

	/* Честная балансировка: не более 1 неподтверждённой задачи на воркер */
	amqp_basic_qos(conn, 1, 0, 1, 0);
	if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_close_clean(conn);
		return NULL;
	}

	amqp_basic_consume(conn, 1, amqp_cstring_bytes(QUEUE_TASKS),
			   amqp_empty_bytes, 0, 0, 0, amqp_empty_table);
	if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
		amqp_close_clean(conn);
		return NULL;
	}

	return conn;
}

static int publish_result(amqp_connection_state_t conn, const char *payload)
{
	amqp_basic_properties_t props;
	memset(&props, 0, sizeof(props));
	props._flags =
		AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
	props.content_type = amqp_cstring_bytes("text/plain");
	props.delivery_mode = 2; /* persistent */

	return amqp_basic_publish(conn, 1, amqp_empty_bytes,
				  amqp_cstring_bytes(QUEUE_RESULTS), 0, 0,
				  &props, amqp_cstring_bytes(payload));
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	const char *host = getenv("RABBITMQ_HOST");
	const char *port_str = getenv("RABBITMQ_PORT");
	const char *user = getenv("RABBITMQ_USER");
	const char *pass = getenv("RABBITMQ_PASS");

	if (!host)
		host = "rabbitmq";
	int port = port_str ? atoi(port_str) : 5672;
	if (!user)
		user = "guest";
	if (!pass)
		pass = "guest";

	char worker_id[64];
	if (gethostname(worker_id, sizeof(worker_id) - 1) != 0)
		snprintf(worker_id, sizeof(worker_id), "worker-%d", getpid());
	worker_id[sizeof(worker_id) - 1] = '\0';

	printf("[worker:%s] starting...\n", worker_id);

	amqp_connection_state_t conn = NULL;

	while (g_running) {
		if (!conn) {
			conn = amqp_connect_setup(host, port, user, pass);
			if (!conn) {
				fprintf(stderr,
					"[worker:%s] waiting for RabbitMQ at %s:%d...\n",
					worker_id, host, port);
				sleep(2);
				continue;
			}
			printf("[worker:%s] connected to RabbitMQ, waiting for tasks\n",
			       worker_id);
		}

		amqp_envelope_t env;
		struct timeval tv = { 1, 0 };

		amqp_maybe_release_buffers(conn);
		amqp_rpc_reply_t res =
			amqp_consume_message(conn, &env, &tv, 0);

		if (res.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
		    res.library_error == AMQP_STATUS_TIMEOUT) {
			continue;
		}

		if (res.reply_type != AMQP_RESPONSE_NORMAL) {
			fprintf(stderr,
				"[worker:%s] connection lost, reconnecting...\n",
				worker_id);
			amqp_close_clean(conn);
			conn = NULL;
			sleep(2);
			continue;
		}

		char body[256];
		size_t copy_len = env.message.body.len < sizeof(body) - 1
					  ? env.message.body.len
					  : sizeof(body) - 1;
		memcpy(body, env.message.body.bytes, copy_len);
		body[copy_len] = '\0';

		uint64_t job_id = 0, chunk_id = 0, start = 0, end = 0;
		if (sscanf(body, "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64,
			   &job_id, &chunk_id, &start, &end) == 4) {
			uint64_t t0 = now_ms();
			uint64_t primes = count_primes(start, end);
			uint64_t elapsed = now_ms() - t0;

			char out[256];
			snprintf(out, sizeof(out),
				 "%" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
				 " %s",
				 job_id, chunk_id, primes, elapsed, worker_id);

			if (publish_result(conn, out) == AMQP_STATUS_OK) {
				amqp_basic_ack(conn, 1, env.delivery_tag, 0);
				printf("[worker:%s] job=%" PRIu64
				       " chunk=%" PRIu64 " [%" PRIu64 "..%" PRIu64
				       "] -> primes=%" PRIu64 " (%" PRIu64
				       " ms)\n",
				       worker_id, job_id, chunk_id, start, end,
				       primes, elapsed);
			} else {
				fprintf(stderr,
					"[worker:%s] publish failed, reconnecting...\n",
					worker_id);
				amqp_destroy_envelope(&env);
				amqp_close_clean(conn);
				conn = NULL;
				sleep(2);
				continue;
			}
		} else {
			fprintf(stderr, "[worker:%s] malformed task: %s\n",
				worker_id, body);
			amqp_basic_ack(conn, 1, env.delivery_tag, 0);
		}

		amqp_destroy_envelope(&env);
	}

	printf("[worker:%s] shutting down\n", worker_id);
	amqp_close_clean(conn);
	return 0;
}