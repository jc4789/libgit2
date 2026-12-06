/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */

#include "common.h"

#ifdef GIT_HTTPS_NOCTURNE

/*
 * The smart HTTP transport over Nocturne's HTTP client (http.h of its C
 * library), as winhttp.c is over WinHTTP. The system makes the connection,
 * its TLS (verified against the system's roots) and its proxy (the system's
 * network.proxy setting); this file makes the smart protocol's requests,
 * follows redirects and answers for credentials.
 *
 * A request's body is whole when the request starts: write keeps what it is
 * given until the first read. The response streams: a thread of the stream
 * runs the request and hands the body to read through a bounded buffer, so a
 * pack of any size never sits whole in memory.
 */

#include "git2.h"
#include "git2/transport.h"
#include "git2/sys/credential.h"
#include "str.h"
#include "net.h"
#include "smart.h"
#include "remote.h"
#include "settings.h"
#include "auth.h"
#include "http.h"

#include <threads.h>
#include <http.h>

/* The server timeout (streams/socket.c; GIT_OPT_SET_SERVER_TIMEOUT): ms per read, 0 for none. */
extern int git_socket_stream__timeout;

/* The body between the request's thread and read. */
#define BODY_BUFFER_SIZE (256 * 1024)

typedef struct {
	const char *method;
	const char *url;           /* after the remote's path */
	const char *request_type;  /* a POST's Content-Type */
	const char *response_type; /* the Content-Type the response must have */
	unsigned initial : 1;      /* the first request of an operation (GIT_REMOTE_REDIRECT_INITIAL) */
} nocturne_service;

static const nocturne_service upload_pack_ls_service = {
	"GET", "/info/refs?service=git-upload-pack",
	NULL, "application/x-git-upload-pack-advertisement", 1
};
static const nocturne_service upload_pack_service = {
	"POST", "/git-upload-pack",
	"application/x-git-upload-pack-request", "application/x-git-upload-pack-result", 0
};
static const nocturne_service receive_pack_ls_service = {
	"GET", "/info/refs?service=git-receive-pack",
	NULL, "application/x-git-receive-pack-advertisement", 1
};
static const nocturne_service receive_pack_service = {
	"POST", "/git-receive-pack",
	"application/x-git-receive-pack-request", "application/x-git-receive-pack-result", 0
};

typedef struct {
	git_net_url url;
	git_credential *cred;
	unsigned url_cred_presented : 1;
} nocturne_server;

typedef struct {
	git_smart_subtransport parent;
	transport_smart *owner;
	nocturne_server server;
} nocturne_subtransport;

/*
 * One request. Its thread writes the head, the body and the end under lock;
 * read takes the body and sets stop when it wants no more.
 *
 * 取り消しは channel の組：要求の待ち（名前引き、接続、握手、送り受け）は cancel の端を見張り
 * （http_stream_hooks の cancel）、end_exchange は他方の端 stop_end を閉じて待ちを ECANCELED で終える。
 */
typedef struct {
	mtx_t lock;
	cnd_t changed;

	/* what the thread asks for: the stream's, valid until the thread is joined */
	char *url;
	char *headers;
	size_t headers_len;
	const char *method;
	const char *body;
	size_t body_len;
	int timeout_ms;

	/* the head, once have_head */
	bool have_head;
	bool head_oom;
	int status;
	char *content_type;
	char *location;
	bool basic_offered;

	/* the body: length bytes from start, around the buffer */
	char *buffer;
	size_t start, length;

	/* the end, once finished */
	bool finished;
	int request_result;
	struct http_transport_result result;
	char error[sizeof(((struct http_resp *)0)->error)];

	/* read's */
	bool stop;

	/* 取り消しの channel の組（無ければ 0）：要求が cancel を見張り、end_exchange が stop_end を閉じる */
	n_handle cancel;
	n_handle stop_end;
} nocturne_exchange;

typedef struct {
	git_smart_subtransport_stream parent;
	const nocturne_service *service;
	git_str body;
	unsigned replay_count;
	nocturne_exchange *exchange;
	thrd_t thread;
	unsigned received : 1; /* the response is accepted: read hands out its body */
} nocturne_stream;

#define OWNING_SUBTRANSPORT(s) ((nocturne_subtransport *)(s)->parent.subtransport)

/* ---------------------------------------------------------------- the request's thread */

/* The value of the first field called name in the head, NULL if there is none or no memory. */
static char *field_value(const char *head, const char *name, bool *oom)
{
	size_t name_len = strlen(name);
	const char *line = head, *end, *value;

	while (*line) {
		if ((end = strstr(line, "\r\n")) == NULL)
			end = line + strlen(line);

		if ((size_t)(end - line) > name_len && line[name_len] == ':' &&
		    git__strncasecmp(line, name, name_len) == 0) {
			char *copy;

			for (value = line + name_len + 1; *value == ' ' || *value == '\t'; value++)
				;
			while (end > value && (end[-1] == ' ' || end[-1] == '\t'))
				end--;

			if ((copy = git__strndup(value, (size_t)(end - value))) == NULL)
				*oom = true;
			return copy;
		}

		line = *end ? end + 2 : end;
	}

	return NULL;
}

/* Whether a challenge of a WWW-Authenticate field is Basic (RFC 9110 11.6.1). */
static bool offers_basic(const char *head)
{
	static const char name[] = "WWW-Authenticate";
	const char *line = head, *end, *p;

	for (; *line; line = *end ? end + 2 : end) {
		bool quoted = false, item_start = true;

		if ((end = strstr(line, "\r\n")) == NULL)
			end = line + strlen(line);

		if ((size_t)(end - line) <= CONST_STRLEN(name) || line[CONST_STRLEN(name)] != ':' ||
		    git__strncasecmp(line, name, CONST_STRLEN(name)) != 0)
			continue;

		for (p = line + CONST_STRLEN(name) + 1; p < end; p++) {
			if (quoted) {
				if (*p == '\\' && p + 1 < end)
					p++;
				else if (*p == '"')
					quoted = false;
			} else if (*p == '"') {
				quoted = true;
			} else if (*p == ',') {
				item_start = true;
			} else if (*p != ' ' && *p != '\t') {
				if (item_start && end - p >= 5 && git__strncasecmp(p, "basic", 5) == 0 &&
				    (p + 5 == end || p[5] == ' ' || p[5] == ','))
					return true;
				item_start = false;
			}
		}
	}

	return false;
}

static int on_head(void *ctx, const struct http_resp *response)
{
	nocturne_exchange *x = ctx;
	const char *head = http_response_headers(response);
	bool oom = false;
	char *content_type = field_value(head, "Content-Type", &oom);
	char *location = field_value(head, "Location", &oom);
	bool basic = offers_basic(head);

	mtx_lock(&x->lock);
	x->status = response->status;
	x->content_type = content_type;
	x->location = location;
	x->basic_offered = basic;
	x->head_oom = oom;
	x->have_head = true;
	cnd_broadcast(&x->changed);
	mtx_unlock(&x->lock);

	/* Only a 200's body is read: any other status ends the request with its head. */
	return response->status == 200 ? 0 : 1;
}

static int on_body(void *ctx, const char *data, size_t len)
{
	nocturne_exchange *x = ctx;

	mtx_lock(&x->lock);

	while (len > 0) {
		size_t end, chunk;

		while (!x->stop && x->length == BODY_BUFFER_SIZE)
			cnd_wait(&x->changed, &x->lock);

		if (x->stop) {
			mtx_unlock(&x->lock);
			return -1;
		}

		end = (x->start + x->length) % BODY_BUFFER_SIZE;
		chunk = min(len, min(BODY_BUFFER_SIZE - x->length, BODY_BUFFER_SIZE - end));

		memcpy(x->buffer + end, data, chunk);
		x->length += chunk;
		data += chunk;
		len -= chunk;

		cnd_broadcast(&x->changed);
	}

	mtx_unlock(&x->lock);
	return 0;
}

static int run_exchange(void *arg)
{
	nocturne_exchange *x = arg;
	struct http_stream_hooks hooks = { on_head, NULL, x->cancel };
	struct http_req request = { 0 };
	struct http_resp *response;
	int result = -1;

	if ((response = calloc(1, sizeof(*response))) != NULL) {
		request.method = x->method;
		request.url = x->url;
		request.headers = x->headers;
		request.body = x->body;
		request.body_len = x->body_len;
		request.timeout_ms = x->timeout_ms;
		request.on_body = on_body;
		request.ctx = x;

		/* No bound: the body streams to read. */
		result = http_request_stream_ex(&request, response, 0, &hooks, NULL, NULL, &x->result);
	}

	mtx_lock(&x->lock);
	x->request_result = result;
	if (!response)
		snprintf(x->error, sizeof(x->error), "out of memory");
	else if (result < 0)
		memcpy(x->error, response->error, sizeof(x->error));
	x->finished = true;
	cnd_broadcast(&x->changed);
	mtx_unlock(&x->lock);

	if (response) {
		http_resp_free(response);
		free(response);
	}

	return 0;
}

/* ---------------------------------------------------------------- the request, from read */

static void exchange_free(nocturne_exchange *x)
{
	if (!x)
		return;

	if (x->headers)
		git__memzero(x->headers, x->headers_len); /* they may carry the credentials */

	git__free(x->url);
	git__free(x->headers);
	git__free(x->content_type);
	git__free(x->location);
	git__free(x->buffer);
	if (x->cancel)
		n_handle_close(x->cancel);
	if (x->stop_end)
		n_handle_close(x->stop_end);
	cnd_destroy(&x->changed);
	mtx_destroy(&x->lock);
	git__free(x);
}

/* Stop the request (if it still runs) and wait for its thread. */
static void end_exchange(nocturne_stream *s)
{
	nocturne_exchange *x = s->exchange;

	if (!x)
		return;

	mtx_lock(&x->lock);
	x->stop = true;
	cnd_broadcast(&x->changed);
	mtx_unlock(&x->lock);

	/* 相手の端が閉じると、要求の網の待ちは ECANCELED で終わる。 */
	if (x->stop_end) {
		n_handle_close(x->stop_end);
		x->stop_end = 0;
	}

	thrd_join(s->thread, NULL);
	exchange_free(x);
	s->exchange = NULL;
}

static int user_agent(git_str *headers)
{
	const char *product = git_settings__user_agent_product();
	const char *comment = git_settings__user_agent();

	GIT_ASSERT(product && comment);

	/* Without a product the system's client names itself. */
	if (!*product)
		return 0;

	git_str_printf(headers, "User-Agent: %s", product);

	if (*comment)
		git_str_printf(headers, " (%s)", comment);

	git_str_puts(headers, "\r\n");
	return git_str_oom(headers) ? -1 : 0;
}

static int apply_credentials(git_str *headers, nocturne_subtransport *t)
{
	git_http_auth_context *basic;

	if (!t->server.cred)
		return 0;

	if (t->server.cred->credtype != GIT_CREDENTIAL_USERPASS_PLAINTEXT) {
		git_error_set(GIT_ERROR_HTTP, "the server's credentials are not a user name and password");
		return GIT_EAUTH;
	}

	if (git_http_auth_basic(&basic, &t->server.url) < 0 ||
	    git_str_puts(headers, "Authorization: ") < 0 ||
	    basic->next_token(headers, basic, t->server.cred) < 0 ||
	    git_str_puts(headers, "\r\n") < 0)
		return -1;

	return 0;
}

/* The request's URL, without the URL's credentials (Authorization carries them). */
static int request_url(git_str *out, nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	git_net_url url = GIT_NET_URL_INIT;
	int error;

	if ((error = git_net_url_joinpath(&url, &t->server.url, s->service->url)) < 0)
		return error;

	git_str_printf(out, "%s://", url.scheme);

	if (git_net_url_is_ipv6(&url))
		git_str_printf(out, "[%s]", url.host);
	else
		git_str_puts(out, url.host);

	if (url.port && !git_net_url_is_default_port(&url))
		git_str_printf(out, ":%s", url.port);

	error = git_net_url_fmt_path(out, &url);
	git_net_url_dispose(&url);

	return error < 0 || git_str_oom(out) ? -1 : 0;
}

static int request_headers(git_str *out, nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	const git_strarray *custom = &t->owner->connect_opts.custom_headers;
	size_t i;
	int error;

	if ((error = user_agent(out)) < 0)
		return error;

	git_str_puts(out, "Pragma: no-cache\r\n");

	if (s->service->request_type) {
		git_str_printf(out, "Content-Type: %s\r\n", s->service->request_type);
		git_str_printf(out, "Accept: %s\r\n", s->service->response_type);
	} else {
		git_str_puts(out, "Accept: */*\r\n");
	}

	if ((error = apply_credentials(out, t)) < 0)
		return error;

	for (i = 0; i < custom->count; i++)
		if (custom->strings[i])
			git_str_printf(out, "%s\r\n", custom->strings[i]);

	return git_str_oom(out) ? -1 : 0;
}

static int start_exchange(nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	git_str url = GIT_STR_INIT, headers = GIT_STR_INIT;
	nocturne_exchange *x;
	int error;

	if (t->owner->connect_opts.proxy_opts.type == GIT_PROXY_SPECIFIED) {
		git_error_set(GIT_ERROR_HTTP,
			"a proxy of the operation's own is not supported: the system's HTTP client "
			"uses the system's proxy setting");
		return -1;
	}

	if ((error = request_url(&url, s)) < 0 ||
	    (error = request_headers(&headers, s)) < 0) {
		git__memzero(headers.ptr, headers.size);
		git_str_dispose(&headers);
		git_str_dispose(&url);
		return error;
	}

	if ((x = git__calloc(1, sizeof(*x))) == NULL)
		goto failed;

	if (mtx_init(&x->lock, mtx_plain) != thrd_success) {
		git__free(x);
		goto failed;
	}

	if (cnd_init(&x->changed) != thrd_success) {
		mtx_destroy(&x->lock);
		git__free(x);
		goto failed;
	}

	x->cancel = x->stop_end = 0;

	x->headers_len = headers.size;
	x->url = git_str_detach(&url);
	x->headers = git_str_detach(&headers);
	x->method = s->service->method;
	x->body = s->body.ptr;
	x->body_len = s->body.size;
	x->timeout_ms = git_socket_stream__timeout > 0 ? git_socket_stream__timeout : 0;
	x->buffer = git__malloc(BODY_BUFFER_SIZE);

	if (!x->buffer) {
		exchange_free(x);
		return -1;
	}

	{
		const struct n_startup_frame *sf = n_process_startup();
		n_handle job = sf ? sf->job : 0;
		n_handle cancel = 0, stop_end = 0;

		if (n_channel_create(job, &stop_end, &cancel) < 0) {
			exchange_free(x);
			git_error_set(GIT_ERROR_OS, "could not make the HTTP request's cancel channel");
			return -1;
		}

		x->cancel = cancel;
		x->stop_end = stop_end;
	}

	if (thrd_create(&s->thread, run_exchange, x) != thrd_success) {
		exchange_free(x);
		git_error_set(GIT_ERROR_OS, "could not start the HTTP request's thread");
		return -1;
	}

	s->exchange = x;
	return 0;

failed:
	git__memzero(headers.ptr, headers.size);
	git_str_dispose(&headers);
	git_str_dispose(&url);
	git_error_set(GIT_ERROR_OS, "could not prepare the HTTP request");
	return -1;
}

/* The error of a request that ended without (the rest of) its response. */
static int exchange_failed(nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	nocturne_exchange *x = s->exchange;
	const char *host = t->server.url.host;

	switch (x->result.error) {
	case HTTP_ERR_TLS_VERIFY:
		git_error_set(GIT_ERROR_SSL, "the certificate of %s is not valid: %s", host, x->error);
		return GIT_ECERTIFICATE;
	case HTTP_ERR_TIMEOUT:
		git_error_set(GIT_ERROR_NET, "the request to %s timed out: %s", host, x->error);
		return GIT_TIMEOUT;
	case HTTP_ERR_NO_MEMORY:
		git_error_set_oom();
		return -1;
	default:
		git_error_set(GIT_ERROR_NET, "the request to %s failed: %s", host, x->error);
		return -1;
	}
}

static int await_head(nocturne_stream *s)
{
	nocturne_exchange *x = s->exchange;
	bool have_head, oom;

	mtx_lock(&x->lock);
	while (!x->have_head && !x->finished)
		cnd_wait(&x->changed, &x->lock);
	have_head = x->have_head;
	oom = x->head_oom;
	mtx_unlock(&x->lock);

	if (!have_head)
		return exchange_failed(s);

	if (oom) {
		git_error_set_oom();
		return -1;
	}

	return 0;
}

static bool allow_redirect(nocturne_stream *s)
{
	switch (OWNING_SUBTRANSPORT(s)->owner->connect_opts.follow_redirects) {
	case GIT_REMOTE_REDIRECT_INITIAL:
		return s->service->initial;
	case GIT_REMOTE_REDIRECT_ALL:
		return true;
	default:
		return false;
	}
}

static int apply_url_credentials(git_credential **cred, unsigned int allowed_types, const char *username, const char *password)
{
	if (!password)
		password = "";

	if (allowed_types & GIT_CREDENTIAL_USERPASS_PLAINTEXT)
		return git_credential_userpass_plaintext_new(cred, username, password);

	return GIT_PASSTHROUGH;
}

/* Credentials for the server's Basic challenge: the URL's first, then the callback's. */
static int acquire_credentials(nocturne_subtransport *t)
{
	nocturne_server *server = &t->server;
	git_remote_connect_options *opts = &t->owner->connect_opts;
	const unsigned int allowed = GIT_CREDENTIAL_USERPASS_PLAINTEXT;
	git_str server_url = GIT_STR_INIT;
	int error = 1;

	git_credential_free(server->cred);
	server->cred = NULL;

	if (!server->url_cred_presented && server->url.username) {
		error = apply_url_credentials(&server->cred, allowed, server->url.username, server->url.password);
		server->url_cred_presented = 1;

		if (error == GIT_PASSTHROUGH)
			error = 1;
	}

	if (error > 0 && opts->callbacks.credentials) {
		if ((error = git_net_url_fmt(&server_url, &server->url)) == 0)
			error = opts->callbacks.credentials(&server->cred, server_url.ptr,
				server->url.username, allowed, opts->callbacks.payload);

		if (error == GIT_PASSTHROUGH)
			error = 1;
	}

	if (error > 0) {
		git_error_set(GIT_ERROR_HTTP, "remote authentication required but no callback set");
		error = GIT_EAUTH;
	}

	git_str_dispose(&server_url);
	return error;
}

/*
 * The certificate check: the system's client verified the certificate before
 * the response came, and does not hand out the certificate itself.
 */
static int certificate_check(nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	git_remote_connect_options *opts = &t->owner->connect_opts;
	git_cert cert = { GIT_CERT_NONE };
	int error;

	if (!opts->callbacks.certificate_check || git__strcmp(t->server.url.scheme, "https") != 0)
		return 0;

	git_error_clear();
	error = opts->callbacks.certificate_check(&cert, 1, t->server.url.host, opts->callbacks.payload);

	if (error == GIT_PASSTHROUGH)
		error = 0;

	if (error < 0 && !git_error_exists())
		git_error_set(GIT_ERROR_HTTP, "user cancelled certificate check");

	return error;
}

/* What the head says: the response is the one wanted, or the request is made again. */
static int handle_head(nocturne_stream *s)
{
	nocturne_subtransport *t = OWNING_SUBTRANSPORT(s);
	nocturne_exchange *x = s->exchange;
	int error;

	switch (x->status) {
	case 301: case 302: case 303: case 307: case 308:
		if (!x->location) {
			git_error_set(GIT_ERROR_HTTP, "redirect without location");
			return -1;
		}

		error = git_net_url_apply_redirect(&t->server.url, x->location, allow_redirect(s), s->service->url);
		end_exchange(s);
		return error;

	case 401:
		if (!x->basic_offered) {
			git_error_set(GIT_ERROR_HTTP, "server requires authentication that we do not support");
			return GIT_EAUTH;
		}

		end_exchange(s);
		return acquire_credentials(t);

	case 407:
		git_error_set(GIT_ERROR_HTTP, "the system's proxy requires authentication");
		return GIT_EAUTH;

	case 200:
		break;

	default:
		git_error_set(GIT_ERROR_HTTP, "unexpected http status code: %d", x->status);
		return -1;
	}

	if (!x->content_type) {
		git_error_set(GIT_ERROR_HTTP, "no content-type header in response");
		return -1;
	}

	if (strcmp(x->content_type, s->service->response_type) != 0) {
		git_error_set(GIT_ERROR_HTTP, "invalid content-type: '%s'", x->content_type);
		return -1;
	}

	if ((error = certificate_check(s)) < 0)
		return error;

	s->received = 1;
	return 0;
}

static int read_body(nocturne_stream *s, char *buffer, size_t buf_size, size_t *bytes_read)
{
	nocturne_exchange *x = s->exchange;
	bool failed;

	mtx_lock(&x->lock);

	while (x->length == 0 && !x->finished)
		cnd_wait(&x->changed, &x->lock);

	if (x->length > 0) {
		size_t n = min(buf_size, min(x->length, BODY_BUFFER_SIZE - x->start));

		memcpy(buffer, x->buffer + x->start, n);
		x->start = (x->start + n) % BODY_BUFFER_SIZE;
		x->length -= n;
		cnd_broadcast(&x->changed);
		mtx_unlock(&x->lock);

		*bytes_read = n;
		return 0;
	}

	failed = x->request_result < 0;
	mtx_unlock(&x->lock);

	/* The whole body has been read: 0 bytes say so. */
	return failed ? exchange_failed(s) : 0;
}

/* ---------------------------------------------------------------- the smart stream */

static int nocturne_stream_read(
	git_smart_subtransport_stream *stream,
	char *buffer,
	size_t buf_size,
	size_t *bytes_read)
{
	nocturne_stream *s = GIT_CONTAINER_OF(stream, nocturne_stream, parent);
	int error;

	*bytes_read = 0;

	while (!s->received) {
		if (s->replay_count++ >= GIT_HTTP_REPLAY_MAX) {
			git_error_set(GIT_ERROR_HTTP, "too many redirects or authentication replays");
			return GIT_ERROR; /* not GIT_EAUTH because the exact cause is not clear */
		}

		if ((error = start_exchange(s)) < 0 ||
		    (error = await_head(s)) < 0 ||
		    (error = handle_head(s)) < 0) {
			end_exchange(s);
			return error;
		}
	}

	return read_body(s, buffer, buf_size, bytes_read);
}

/* A POST's body: kept until the first read starts the request. */
static int nocturne_stream_write(
	git_smart_subtransport_stream *stream,
	const char *buffer,
	size_t len)
{
	nocturne_stream *s = GIT_CONTAINER_OF(stream, nocturne_stream, parent);

	if (s->exchange || s->received) {
		git_error_set(GIT_ERROR_HTTP, "cannot write to a request that has been sent");
		return -1;
	}

	return git_str_put(&s->body, buffer, len);
}

static void nocturne_stream_free(git_smart_subtransport_stream *stream)
{
	nocturne_stream *s = GIT_CONTAINER_OF(stream, nocturne_stream, parent);

	end_exchange(s);
	git_str_dispose(&s->body);
	git__free(s);
}

static const nocturne_service *select_service(git_smart_service_t action)
{
	switch (action) {
	case GIT_SERVICE_UPLOADPACK_LS:
		return &upload_pack_ls_service;
	case GIT_SERVICE_UPLOADPACK:
		return &upload_pack_service;
	case GIT_SERVICE_RECEIVEPACK_LS:
		return &receive_pack_ls_service;
	case GIT_SERVICE_RECEIVEPACK:
		return &receive_pack_service;
	}

	return NULL;
}

static int nocturne_action(
	git_smart_subtransport_stream **out,
	git_smart_subtransport *subtransport,
	const char *url,
	git_smart_service_t action)
{
	nocturne_subtransport *t = GIT_CONTAINER_OF(subtransport, nocturne_subtransport, parent);
	const nocturne_service *service;
	nocturne_stream *s;
	int error;

	GIT_ASSERT_ARG(out);
	*out = NULL;

	/* After a redirect the redirected URL stays: credentials go on to its server. */
	if (!git_net_url_valid(&t->server.url) &&
	    (error = git_net_url_parse(&t->server.url, url)) < 0)
		return error;

	if ((service = select_service(action)) == NULL) {
		git_error_set(GIT_ERROR_HTTP, "invalid action");
		return -1;
	}

	s = git__calloc(1, sizeof(nocturne_stream));
	GIT_ERROR_CHECK_ALLOC(s);

	s->service = service;
	s->parent.subtransport = &t->parent;
	s->parent.read = nocturne_stream_read;
	s->parent.write = nocturne_stream_write;
	s->parent.free = nocturne_stream_free;

	*out = &s->parent;
	return 0;
}

static int nocturne_close(git_smart_subtransport *subtransport)
{
	nocturne_subtransport *t = GIT_CONTAINER_OF(subtransport, nocturne_subtransport, parent);

	git_credential_free(t->server.cred);
	t->server.cred = NULL;
	t->server.url_cred_presented = 0;
	git_net_url_dispose(&t->server.url);

	return 0;
}

static void nocturne_free(git_smart_subtransport *subtransport)
{
	nocturne_subtransport *t = GIT_CONTAINER_OF(subtransport, nocturne_subtransport, parent);

	nocturne_close(subtransport);
	git__free(t);
}

int git_smart_subtransport_http(git_smart_subtransport **out, git_transport *owner, void *param)
{
	nocturne_subtransport *t;

	GIT_UNUSED(param);
	GIT_ASSERT_ARG(out);

	t = git__calloc(1, sizeof(nocturne_subtransport));
	GIT_ERROR_CHECK_ALLOC(t);

	t->owner = (transport_smart *)owner;
	t->parent.action = nocturne_action;
	t->parent.close = nocturne_close;
	t->parent.free = nocturne_free;

	*out = &t->parent;
	return 0;
}

#endif /* GIT_HTTPS_NOCTURNE */
