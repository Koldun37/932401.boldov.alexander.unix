#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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

#define MAX_JOBS    64
#define MAX_CHUNKS  256
#define MAX_WORKERS 64
#define RESP_CAP    65536

typedef struct {
	uint64_t id;
	uint64_t n;
	int chunks_total;
	int chunks_done;
	uint8_t chunk_seen[MAX_CHUNKS];
	uint64_t primes_found;
	uint64_t start_ms;
	uint64_t end_ms;
	uint64_t sum_compute_ms;
	int done;
} Job;

typedef struct {
	char id[64];
	uint64_t tasks_done;
	uint64_t total_compute_ms;
} WorkerStat;

static volatile sig_atomic_t g_running = 1;

static const char *g_rmq_host = "rabbitmq";
static int g_rmq_port = 5672;
static const char *g_rmq_user = "guest";
static const char *g_rmq_pass = "guest";

static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_pub_mtx = PTHREAD_MUTEX_INITIALIZER;

static Job g_jobs[MAX_JOBS];
static int g_job_count = 0;

static WorkerStat g_workers[MAX_WORKERS];
static int g_worker_count = 0;

static amqp_connection_state_t g_pub_conn = NULL;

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

static void amqp_close_clean(amqp_connection_state_t conn)
{
	if (!conn)
		return;
	amqp_channel_close(conn, 1, AMQP_REPLY_SUCCESS);
	amqp_connection_close(conn, AMQP_REPLY_SUCCESS);
	amqp_destroy_connection(conn);
}

static amqp_connection_state_t amqp_open_base(void)
{
	amqp_connection_state_t conn = amqp_new_connection();
	if (!conn)
		return NULL;

	amqp_socket_t *sock = amqp_tcp_socket_new(conn);
	if (!sock ||
	    amqp_socket_open(sock, g_rmq_host, g_rmq_port) != AMQP_STATUS_OK) {
		amqp_destroy_connection(conn);
		return NULL;
	}

	amqp_rpc_reply_t r = amqp_login(conn, "/", 0, 131072, 0,
					AMQP_SASL_METHOD_PLAIN, g_rmq_user,
					g_rmq_pass);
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

	return conn;
}

static int publish_task(const char *payload)
{
	amqp_basic_properties_t props;
	memset(&props, 0, sizeof(props));
	props._flags =
		AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
	props.content_type = amqp_cstring_bytes("text/plain");
	props.delivery_mode = 2;

	pthread_mutex_lock(&g_pub_mtx);

	for (int attempt = 0; attempt < 2; attempt++) {
		if (!g_pub_conn)
			g_pub_conn = amqp_open_base();

		if (g_pub_conn) {
			int st = amqp_basic_publish(
				g_pub_conn, 1, amqp_empty_bytes,
				amqp_cstring_bytes(QUEUE_TASKS), 0, 0, &props,
				amqp_cstring_bytes(payload));
			if (st == AMQP_STATUS_OK) {
				pthread_mutex_unlock(&g_pub_mtx);
				return 0;
			}
			amqp_close_clean(g_pub_conn);
			g_pub_conn = NULL;
		}
	}

	pthread_mutex_unlock(&g_pub_mtx);
	return -1;
}

static void record_result(uint64_t job_id, uint64_t chunk_id, uint64_t primes,
			  uint64_t elapsed_ms, const char *worker_id)
{
	pthread_mutex_lock(&g_state_mtx);

	/* Обновляем статистику воркера */
	int widx = -1;
	for (int i = 0; i < g_worker_count; i++) {
		if (strcmp(g_workers[i].id, worker_id) == 0) {
			widx = i;
			break;
		}
	}
	if (widx < 0 && g_worker_count < MAX_WORKERS) {
		widx = g_worker_count++;
		snprintf(g_workers[widx].id, sizeof(g_workers[widx].id), "%s",
			 worker_id);
		g_workers[widx].tasks_done = 0;
		g_workers[widx].total_compute_ms = 0;
	}
	if (widx >= 0) {
		g_workers[widx].tasks_done++;
		g_workers[widx].total_compute_ms += elapsed_ms;
	}

	/* Обновляем состояние задачи */
	for (int i = 0; i < g_job_count; i++) {
		Job *j = &g_jobs[i];
		if (j->id != job_id)
			continue;

		if (chunk_id < (uint64_t)j->chunks_total &&
		    !j->chunk_seen[chunk_id]) {
			j->chunk_seen[chunk_id] = 1;
			j->chunks_done++;
			j->primes_found += primes;
			j->sum_compute_ms += elapsed_ms;

			if (j->chunks_done >= j->chunks_total && !j->done) {
				j->done = 1;
				j->end_ms = now_ms();
				printf("[manager] job=%" PRIu64
				       " DONE: primes(1..%" PRIu64 ")=%" PRIu64
				       ", wall=%" PRIu64 " ms, cpu_sum=%" PRIu64
				       " ms\n",
				       j->id, j->n, j->primes_found,
				       j->end_ms - j->start_ms,
				       j->sum_compute_ms);
			}
		}
		break;
	}

	pthread_mutex_unlock(&g_state_mtx);
}

static void *results_consumer_thread(void *arg)
{
	(void)arg;
	amqp_connection_state_t conn = NULL;

	while (g_running) {
		if (!conn) {
			conn = amqp_open_base();
			if (!conn) {
				sleep(2);
				continue;
			}
			amqp_basic_consume(conn, 1,
					   amqp_cstring_bytes(QUEUE_RESULTS),
					   amqp_empty_bytes, 0, 0, 0,
					   amqp_empty_table);
			if (amqp_get_rpc_reply(conn).reply_type !=
			    AMQP_RESPONSE_NORMAL) {
				amqp_close_clean(conn);
				conn = NULL;
				sleep(2);
				continue;
			}
			printf("[manager] results consumer connected\n");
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
				"[manager] results consumer lost connection, reconnecting...\n");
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

		uint64_t job_id = 0, chunk_id = 0, primes = 0, elapsed = 0;
		char worker_id[64] = { 0 };
		if (sscanf(body,
			   "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
			   " %63s",
			   &job_id, &chunk_id, &primes, &elapsed,
			   worker_id) == 5) {
			record_result(job_id, chunk_id, primes, elapsed,
				      worker_id);
		}

		amqp_basic_ack(conn, 1, env.delivery_tag, 0);
		amqp_destroy_envelope(&env);
	}

	amqp_close_clean(conn);
	return NULL;
}

static uint64_t parse_query_u64(const char *query, const char *key,
				uint64_t def_val)
{
	if (!query)
		return def_val;

	size_t klen = strlen(key);
	const char *p = query;
	while (*p) {
		if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
			char *end = NULL;
			unsigned long long v =
				strtoull(p + klen + 1, &end, 10);
			if (end != p + klen + 1)
				return (uint64_t)v;
		}
		p = strchr(p, '&');
		if (!p)
			break;
		p++;
	}
	return def_val;
}

static void send_all(int fd, const char *buf, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, buf + sent, len - sent, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		sent += (size_t)n;
	}
}

static void send_json(int fd, int status_code, const char *status_text,
		      const char *json)
{
	char hdr[256];
	size_t body_len = strlen(json);
	int hdr_len = snprintf(
		hdr, sizeof(hdr),
		"HTTP/1.1 %d %s\r\n"
		"Content-Type: application/json\r\n"
		"Content-Length: %zu\r\n"
		"Connection: close\r\n\r\n",
		status_code, status_text, body_len);
	send_all(fd, hdr, (size_t)hdr_len);
	send_all(fd, json, body_len);
}

static size_t append_job_json(char *buf, size_t pos, size_t cap, const Job *j)
{
	if (pos >= cap)
		return pos;
	uint64_t wall = (j->done ? j->end_ms : now_ms()) - j->start_ms;
	int n = snprintf(
		buf + pos, cap - pos,
		"{\"id\":%" PRIu64 ",\"n\":%" PRIu64
		",\"chunks_total\":%d,\"chunks_done\":%d"
		",\"status\":\"%s\",\"primes_found\":%" PRIu64
		",\"wall_time_ms\":%" PRIu64 ",\"sum_compute_ms\":%" PRIu64 "}",
		j->id, j->n, j->chunks_total, j->chunks_done,
		j->done ? "done" : "running", j->primes_found, wall,
		j->sum_compute_ms);
	if (n < 0)
		return pos;
	return pos + ((size_t)n < cap - pos ? (size_t)n : cap - pos - 1);
}

static void handle_create_job(int fd, const char *query)
{
	uint64_t n = parse_query_u64(query, "n", 10000000ULL);
	uint64_t chunks_u64 = parse_query_u64(query, "chunks", 12ULL);

	if (n < 2)
		n = 2;
	if (n > 1000000000ULL)
		n = 1000000000ULL;
	if (chunks_u64 < 1)
		chunks_u64 = 1;
	if (chunks_u64 > MAX_CHUNKS)
		chunks_u64 = MAX_CHUNKS;
	if (chunks_u64 > n)
		chunks_u64 = n;

	int chunks = (int)chunks_u64;

	pthread_mutex_lock(&g_state_mtx);
	if (g_job_count >= MAX_JOBS) {
		pthread_mutex_unlock(&g_state_mtx);
		send_json(fd, 503, "Service Unavailable",
			  "{\"error\":\"max jobs limit reached\"}\n");
		return;
	}

	Job *j = &g_jobs[g_job_count++];
	memset(j, 0, sizeof(*j));
	j->id = (uint64_t)g_job_count;
	j->n = n;
	j->chunks_total = chunks;
	j->start_ms = now_ms();
	uint64_t job_id = j->id;
	pthread_mutex_unlock(&g_state_mtx);

	uint64_t base = n / (uint64_t)chunks;
	uint64_t rem = n % (uint64_t)chunks;
	uint64_t cur = 1;

	for (int c = 0; c < chunks; c++) {
		uint64_t sz = base + ((uint64_t)c < rem ? 1 : 0);
		uint64_t start = cur;
		uint64_t end = cur + sz - 1;
		cur = end + 1;

		char msg[128];
		snprintf(msg, sizeof(msg),
			 "%" PRIu64 " %d %" PRIu64 " %" PRIu64, job_id, c,
			 start, end);
		if (publish_task(msg) != 0) {
			send_json(fd, 502, "Bad Gateway",
				  "{\"error\":\"failed to publish to RabbitMQ\"}\n");
			return;
		}
	}

	printf("[manager] created job=%" PRIu64 " (n=%" PRIu64 ", chunks=%d)\n",
	       job_id, n, chunks);

	char resp[256];
	snprintf(resp, sizeof(resp),
		 "{\"job_id\":%" PRIu64 ",\"n\":%" PRIu64
		 ",\"chunks\":%d,\"status\":\"running\"}\n",
		 job_id, n, chunks);
	send_json(fd, 202, "Accepted", resp);
}

static void handle_list_jobs(int fd)
{
	char *buf = malloc(RESP_CAP);
	if (!buf) {
		send_json(fd, 500, "Internal Server Error",
			  "{\"error\":\"oom\"}\n");
		return;
	}

	size_t pos = 0;
	pos += (size_t)snprintf(buf + pos, RESP_CAP - pos, "{\"jobs\":[");

	pthread_mutex_lock(&g_state_mtx);
	for (int i = 0; i < g_job_count; i++) {
		if (i > 0 && pos < RESP_CAP - 1)
			buf[pos++] = ',';
		pos = append_job_json(buf, pos, RESP_CAP - 4, &g_jobs[i]);
	}
	pthread_mutex_unlock(&g_state_mtx);

	snprintf(buf + pos, RESP_CAP - pos, "]}\n");
	send_json(fd, 200, "OK", buf);
	free(buf);
}

static void handle_get_job(int fd, uint64_t job_id)
{
	char buf[512];
	int found = 0;

	pthread_mutex_lock(&g_state_mtx);
	for (int i = 0; i < g_job_count; i++) {
		if (g_jobs[i].id == job_id) {
			size_t pos = append_job_json(buf, 0, sizeof(buf) - 2,
						     &g_jobs[i]);
			buf[pos++] = '\n';
			buf[pos] = '\0';
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&g_state_mtx);

	if (found)
		send_json(fd, 200, "OK", buf);
	else
		send_json(fd, 404, "Not Found", "{\"error\":\"job not found\"}\n");
}

static void handle_stats(int fd)
{
	char *buf = malloc(RESP_CAP);
	if (!buf) {
		send_json(fd, 500, "Internal Server Error",
			  "{\"error\":\"oom\"}\n");
		return;
	}

	size_t pos = 0;
	uint64_t total_tasks = 0;

	pthread_mutex_lock(&g_state_mtx);
	for (int i = 0; i < g_worker_count; i++)
		total_tasks += g_workers[i].tasks_done;

	pos += (size_t)snprintf(buf + pos, RESP_CAP - pos,
				"{\"workers_seen\":%d,\"total_tasks_done\":%" PRIu64
				",\"workers\":[",
				g_worker_count, total_tasks);

	for (int i = 0; i < g_worker_count; i++) {
		if (i > 0 && pos < RESP_CAP - 1)
			buf[pos++] = ',';
		int n = snprintf(buf + pos, RESP_CAP - pos - 4,
				 "{\"worker_id\":\"%s\",\"tasks_done\":%" PRIu64
				 ",\"total_compute_ms\":%" PRIu64 "}",
				 g_workers[i].id, g_workers[i].tasks_done,
				 g_workers[i].total_compute_ms);
		if (n > 0)
			pos += ((size_t)n < RESP_CAP - pos - 4)
				       ? (size_t)n
				       : (RESP_CAP - pos - 5);
	}
	pthread_mutex_unlock(&g_state_mtx);

	snprintf(buf + pos, RESP_CAP - pos, "]}\n");
	send_json(fd, 200, "OK", buf);
	free(buf);
}

static void handle_client(int fd)
{
	char req[4096];
	ssize_t n = recv(fd, req, sizeof(req) - 1, 0);
	if (n <= 0)
		return;
	req[n] = '\0';

	char method[16] = { 0 };
	char target[256] = { 0 };
	if (sscanf(req, "%15s %255s", method, target) != 2) {
		send_json(fd, 400, "Bad Request",
			  "{\"error\":\"bad request\"}\n");
		return;
	}

	char *query = strchr(target, '?');
	if (query)
		*query++ = '\0';

	if (strcmp(method, "GET") == 0 && strcmp(target, "/") == 0) {
		send_json(
			fd, 200, "OK",
			"{\"service\":\"distributed-prime-counter\","
			"\"endpoints\":[\"POST /jobs?n=15000000&chunks=12\","
			"\"GET /jobs\",\"GET /jobs/<id>\",\"GET /stats\",\"GET /health\"]}\n");
	} else if (strcmp(method, "GET") == 0 &&
		   strcmp(target, "/health") == 0) {
		send_json(fd, 200, "OK", "{\"status\":\"ok\"}\n");
	} else if (strcmp(method, "POST") == 0 &&
		   strcmp(target, "/jobs") == 0) {
		handle_create_job(fd, query);
	} else if (strcmp(method, "GET") == 0 && strcmp(target, "/jobs") == 0) {
		handle_list_jobs(fd);
	} else if (strcmp(method, "GET") == 0 &&
		   strncmp(target, "/jobs/", 6) == 0) {
		uint64_t id = strtoull(target + 6, NULL, 10);
		handle_get_job(fd, id);
	} else if (strcmp(method, "GET") == 0 &&
		   strcmp(target, "/stats") == 0) {
		handle_stats(fd);
	} else {
		send_json(fd, 404, "Not Found", "{\"error\":\"not found\"}\n");
	}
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

	const char *env_host = getenv("RABBITMQ_HOST");
	const char *env_port = getenv("RABBITMQ_PORT");
	const char *env_user = getenv("RABBITMQ_USER");
	const char *env_pass = getenv("RABBITMQ_PASS");
	const char *env_http = getenv("HTTP_PORT");

	if (env_host)
		g_rmq_host = env_host;
	if (env_port)
		g_rmq_port = atoi(env_port);
	if (env_user)
		g_rmq_user = env_user;
	if (env_pass)
		g_rmq_pass = env_pass;
	int http_port = env_http ? atoi(env_http) : 8080;

	/* Ждём готовности RabbitMQ при старте */
	while (g_running && !g_pub_conn) {
		g_pub_conn = amqp_open_base();
		if (!g_pub_conn) {
			fprintf(stderr,
				"[manager] waiting for RabbitMQ at %s:%d...\n",
				g_rmq_host, g_rmq_port);
			sleep(2);
		}
	}

	pthread_t consumer_tid;
	if (pthread_create(&consumer_tid, NULL, results_consumer_thread,
			   NULL) != 0) {
		perror("pthread_create");
		return 1;
	}

	int srv_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (srv_fd < 0) {
		perror("socket");
		return 1;
	}

	int opt = 1;
	setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons((uint16_t)http_port);

	if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(srv_fd);
		return 1;
	}

	if (listen(srv_fd, 64) < 0) {
		perror("listen");
		close(srv_fd);
		return 1;
	}

	printf("[manager] HTTP server listening on port %d\n", http_port);

	while (g_running) {
		int client_fd = accept(srv_fd, NULL, NULL);
		if (client_fd < 0) {
			if (errno == EINTR)
				continue;
			perror("accept");
			break;
		}
		handle_client(client_fd);
		close(client_fd);
	}

	printf("[manager] shutting down\n");
	close(srv_fd);
	pthread_join(consumer_tid, NULL);

	pthread_mutex_lock(&g_pub_mtx);
	amqp_close_clean(g_pub_conn);
	g_pub_conn = NULL;
	pthread_mutex_unlock(&g_pub_mtx);

	return 0;
}