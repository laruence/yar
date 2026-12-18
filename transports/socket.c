/*
  +----------------------------------------------------------------------+
  | Yar - Light, concurrent RPC framework                                |
  +----------------------------------------------------------------------+
  | Copyright (c) 2012-2013 The PHP Group                                |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,      |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | http://www.php.net/license/3_01.txt                                  |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Author:  Xinchen Hui   <laruence@php.net>                            |
  +----------------------------------------------------------------------+
*/

/* $Id$ */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "php_network.h"

#ifndef PHP_WIN32
#define php_select(m, r, w, e, t)   select(m, r, w, e, t)
#else
#include "win32/select.h"
#include "win32/time.h"
#endif

#include "php_yar.h"
#include "yar_protocol.h"
#include "yar_request.h"
#include "yar_response.h"
#include "yar_transport.h"
#include "yar_packager.h"
#include "yar_exception.h"
#include "ext/standard/php_var.h" /* for serialize */
#include "transports/yar_socket.h"

#ifdef ENABLE_EPOLL
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#endif

#define MAX_BODY_LEN 1024 * 1024 * 10 /* 10 M */

#ifdef ENABLE_EPOLL

#define YAR_SOCK_MULTI_MAX_BODY (1024 * 1024 * 10)  /* 10M,与 MAX_BODY_LEN 一致 */
#define YAR_SOCK_PACKAGER_TAG_LEN 8                 /* "PHP\0YAR_" */

typedef enum {
	YAR_SOCK_ST_CONNECTING = 0,
	YAR_SOCK_ST_SENDING,
	YAR_SOCK_ST_READ_HEADER,
	YAR_SOCK_ST_READ_BODY,
	YAR_SOCK_ST_DONE
} yar_sock_multi_state_t;

typedef struct _yar_sock_multi_task_t {
	yar_transport_interface_t *transport;   /* 持有 php_stream,close 时释放 */
	yar_call_data_t         *calldata;      /* 来自 call(),回调上抛 */
	zend_ulong               id;            /* request->id,响应匹配 */

	int                      fd;
	yar_sock_multi_state_t   state;

	/* 发送侧 */
	char                    *out;           /* header+body 已打包字节(emalloc) */
	size_t                   out_len;
	size_t                   out_sent;

	/* 接收侧 */
	char                     hdr_buf[sizeof(yar_header_t)];
	size_t                   hdr_recvd;
	char                    *body;          /* emalloc,body_len */
	size_t                   body_len;
	size_t                   body_recvd;

	/* 超时 */
	zend_ulong               deadline_ms;   /* 绝对截止时刻(毫秒) */

	struct _yar_sock_multi_task_t *next;
} yar_sock_multi_task_t;

typedef struct _yar_sock_multi_data_t {
	yar_sock_multi_task_t *head;
	int                    epfd;
	int                    count;           /* 已 add 的 task 总数 */
	int                    pending;         /* 尚未 DONE 的 task 数 */
} yar_sock_multi_data_t;

#endif /* ENABLE_EPOLL */

int php_yar_socket_open(yar_transport_interface_t *self, zend_string *address, long flags, char **err_msg) /* {{{ */ {
	yar_socket_data_t *data = (yar_socket_data_t *)self->data;
	struct timeval tv;
	php_stream *stream = NULL;
	zend_string *errstr = NULL;
	char *persistent_key = NULL;
	void **options = (void**)*err_msg;
	int err;

	if (options && options[YAR_OPT_CONNECT_TIMEOUT]) {
		tv.tv_sec = (zend_ulong)(((zend_ulong)options[YAR_OPT_CONNECT_TIMEOUT]) / 1000);
		tv.tv_usec = (zend_ulong)((((zend_ulong)options[YAR_OPT_CONNECT_TIMEOUT]) % 1000) * 1000);
	} else {
		tv.tv_sec = (zend_ulong)(YAR_G(connect_timeout) / 1000);
		tv.tv_usec = (zend_ulong)((YAR_G(connect_timeout) % 1000) * 1000);
	}

	if (flags & YAR_PROTOCOL_PERSISTENT) {
		data->persistent = 1;
		spprintf(&persistent_key, 0, "yar_%s", ZSTR_VAL(address));
	} else {
		data->persistent = 0;
	}

	stream = php_stream_xport_create(ZSTR_VAL(address), ZSTR_LEN(address), 0, STREAM_XPORT_CLIENT|STREAM_XPORT_CONNECT, persistent_key, &tv, NULL, &errstr, &err);

	if (persistent_key) {
		efree(persistent_key);
	}

	if (stream == NULL) {
		spprintf(err_msg, 0, "Unable to connect to %s (%s)", ZSTR_VAL(address), strerror(errno));
		efree(errstr);
		return 0;
	}

	php_stream_set_option(stream, PHP_STREAM_OPTION_BLOCKING, 0, NULL);

#if ZEND_DEBUG
	stream->__exposed++;
#endif

	data->stream = stream;
		
	return 1;
} /* }}} */

void php_yar_socket_close(yar_transport_interface_t* self) /* {{{ */ {
	yar_socket_data_t *data = (yar_socket_data_t *)self->data;

	if (!data) {
		return;
	}

	if (!data->persistent && data->stream) {
		php_stream_close(data->stream);
	}

	efree(data);
	efree(self);

	return;
}
/* }}} */

yar_response_t * php_yar_socket_exec(yar_transport_interface_t* self, yar_request_t *request) /* {{{ */ {
	fd_set rfds;
	struct timeval tv;
	int fd, timeout;
	size_t recvd, total_recvd;
	yar_header_t *header;
	yar_response_t *response;
   	size_t len = 0;
	char buf[RECV_BUF_SIZE], *payload = NULL;
	yar_socket_data_t *data = (yar_socket_data_t *)self->data;

	response = ecalloc(1, sizeof(yar_response_t));
	if ((FAILURE == php_stream_cast(data->stream, PHP_STREAM_AS_FD_FOR_SELECT|PHP_STREAM_CAST_INTERNAL, (void*)&fd, 1)) || fd < 0) {
		len = snprintf(buf, sizeof(buf), "Unable cast socket fd form stream (%s)", strerror(errno));
		php_yar_response_set_error(response, YAR_ERR_TRANSPORT, buf, len);
		return response;
	}

	if (request->options == NULL || request->options[YAR_OPT_TIMEOUT] == NULL) {
		timeout = YAR_G(timeout);
	} else {
		timeout = (zend_ulong)request->options[YAR_OPT_TIMEOUT];
	}

	tv.tv_sec = (zend_ulong)(timeout / 1000);
	tv.tv_usec = (zend_ulong)((timeout % 1000) * 1000);

	FD_ZERO(&rfds);
wait_io:
	do {
		int ret;
		PHP_SAFE_FD_SET(fd, &rfds);
		ret = php_select(fd+1, &rfds, NULL, NULL, &tv);

		if (ret == -1) {
			len = snprintf(buf, sizeof(buf), "Unable to select %d '%s'", fd, strerror(errno));
			php_yar_response_set_error(response, YAR_ERR_TRANSPORT, buf, len);
			return response;
		} else if (ret == 0) {
			len = snprintf(buf, sizeof(buf), "select timeout %dms reached", timeout);
			php_yar_response_set_error(response, YAR_ERR_TRANSPORT, buf, len);
			return response;
		}
	} while (!PHP_SAFE_FD_ISSET(fd, &rfds));

	if (!payload) {
		if ((recvd = (php_stream_xport_recvfrom(data->stream, buf, sizeof(buf), 0, NULL, NULL, NULL))) > 0) {
			if (recvd < sizeof(yar_header_t)) {
				php_yar_error(response, YAR_ERR_PROTOCOL, "malformed response header, insufficient bytes recieved");
				return response;
			}
			if (!(header = php_yar_protocol_parse(buf))) {
				php_yar_error(response, YAR_ERR_PROTOCOL, "malformed response header '%.32s'", buf);
				return response;
			}
			if (header->body_len > MAX_BODY_LEN) {
				php_yar_error(response, YAR_ERR_PROTOCOL, "response body too large %u", header->body_len);
				return response;
			}

			payload = emalloc(header->body_len + 1);
			len = header->body_len;
			total_recvd = recvd - sizeof(yar_header_t);

			if (UNEXPECTED(total_recvd > len)) {
				/* the peer sent more bytes than its header claims, trust body_len */
				total_recvd = len;
			}

			memcpy(payload, buf + sizeof(yar_header_t), total_recvd);
			if (recvd < (sizeof(yar_header_t) + len)) {
				goto wait_io;
			}
		} else if (recvd == 0) {
			php_yar_response_set_error(response, YAR_ERR_TRANSPORT, ZEND_STRL("server closed connection prematurely"));
			return response;
		} else {
			/* this should never happen */
			ZEND_ASSERT(0);
			goto wait_io;
		}
	} else {
		if ((recvd = php_stream_xport_recvfrom(data->stream, payload + total_recvd, len - total_recvd, 0, NULL, NULL, NULL)) > 0) {
			total_recvd += recvd;
		} else if (recvd == 0) {
			php_yar_response_set_error(response, YAR_ERR_TRANSPORT, ZEND_STRL("server closed connection prematurely"));
			efree(payload);
			return response;
		}
		if (total_recvd < len) {
			goto wait_io;
		}
	}

	if (len) {
		char *msg;
		zval *retval, zv;

		/* json and msgpack requires EOI byte */
		payload[len] = '\0';
		if (!(retval = php_yar_packager_unpack(payload, len, &msg, &zv))) {
			php_yar_response_set_error(response, YAR_ERR_PACKAGER, msg, strlen(msg));
			efree(payload);
			efree(msg);
			return response;
		}

		php_yar_response_map_retval(response, retval);
		DEBUG_C(ZEND_ULONG_FMT": server response content packaged by '%.*s', len '%ld', content '%.32s'",
				response->id, 7, payload, header->body_len, payload + 8);
		efree(payload);
		zval_ptr_dtor(retval);

		/* a zero id is sent by the server for requests it failed to parse,
		 * accept those without matching */
		if (UNEXPECTED(response->id && (zend_ulong)response->id != request->id)) {
			php_yar_error(response, YAR_ERR_PROTOCOL, "response id mismatch, expect " ZEND_ULONG_FMT ", got " ZEND_ULONG_FMT,
					request->id, (zend_ulong)response->id);
		}
	} else {
		php_yar_response_set_error(response, YAR_ERR_EMPTY_RESPONSE, ZEND_STRL("empty response"));
	}

	return response;
} /* }}} */

int php_yar_socket_send(yar_transport_interface_t* self, yar_request_t *request, char **msg) /* {{{ */ {
	fd_set rfds;
	zend_string *payload;
	struct timeval tv;
	int ret, fd, timeout;
	char buf[SEND_BUF_SIZE];
	yar_header_t header = {0};
	yar_socket_data_t *data = (yar_socket_data_t *)self->data;
	size_t bytes_left = 0, bytes_sent = 0;

	if ((FAILURE == php_stream_cast(data->stream, PHP_STREAM_AS_FD_FOR_SELECT|PHP_STREAM_CAST_INTERNAL, (void*)&fd, 1)) || fd < 0) {
		spprintf(msg, 0, "Unable cast socket fd form stream (%s)", strerror(errno));
		return 0;
	}

	if (!(payload = php_yar_request_pack(request, msg))) {
		return 0;
	}

	DEBUG_C(ZEND_ULONG_FMT": pack request by '%.*s', result len '%ld', content: '%.32s'", 
			request->id, 7, ZSTR_VAL(payload), ZSTR_LEN(payload), ZSTR_VAL(payload) + 8);

	if (request->options == NULL) {
		timeout = (zend_ulong)(YAR_G(timeout));
		php_yar_protocol_render(&header, request->id, "Yar TCP Client", NULL, ZSTR_LEN(payload), data->persistent);
	} else {
		char *provider, *token;

		if (request->options[YAR_OPT_PROVIDER]) {
			provider = (char*)(ZSTR_VAL((zend_string*)request->options[YAR_OPT_PROVIDER]));
		} else {
			provider = "Yar TCP Client";
		}
		if (request->options[YAR_OPT_TOKEN]) {
			token = (char*)ZSTR_VAL((zend_string*)request->options[YAR_OPT_TOKEN]);
		} else {
			token = NULL;
		}
		if (request->options[YAR_OPT_TIMEOUT]) {
			timeout = (zend_ulong)request->options[YAR_OPT_TIMEOUT];
		} else {
			timeout = (zend_ulong)(YAR_G(timeout));
		}
		/* for tcp/unix RPC, we need another way to supports auth */
		php_yar_protocol_render(&header, request->id, provider, token, ZSTR_LEN(payload), data->persistent/*YAR_OPT_PERSISTENT*/);
	}

	memcpy(buf, (char *)&header, sizeof(yar_header_t));

	tv.tv_sec = (zend_ulong)(timeout/1000);
	tv.tv_usec = (zend_ulong)((timeout % 1000) * 1000);

	FD_ZERO(&rfds);
	do {
		PHP_SAFE_FD_SET(fd, &rfds);
		ret = php_select(fd+1, NULL, &rfds, NULL, &tv);
		if (ret == -1) {
			zend_string_release(payload);
			spprintf(msg, 0, "select error '%s'", strerror(errno));
			return 0;
		} else if (ret == 0) {
			zend_string_release(payload);
			spprintf(msg, 0, "select timeout %dms reached", timeout);
			return 0;
		}
	} while (!PHP_SAFE_FD_ISSET(fd, &rfds));

	if (ZSTR_LEN(payload) > (sizeof(buf) - sizeof(yar_header_t))) {
		memcpy(buf + sizeof(yar_header_t), ZSTR_VAL(payload), sizeof(buf) - sizeof(yar_header_t));
		if ((ret = php_stream_xport_sendto(data->stream, buf, sizeof(buf), 0, NULL, 0)) < 0) {
			zend_string_release(payload);
			spprintf(msg, 0, "unable to send data");
			return 0;
		}
	} else {
		memcpy(buf + sizeof(yar_header_t), ZSTR_VAL(payload), ZSTR_LEN(payload));
		if ((ret = php_stream_xport_sendto(data->stream, buf, sizeof(yar_header_t) + ZSTR_LEN(payload), 0, NULL, 0)) < 0) {
			zend_string_release(payload);
			spprintf(msg, 0, "unable to send data");
			return 0;
		}
	}

	bytes_sent = ret - sizeof(yar_header_t);
	bytes_left = ZSTR_LEN(payload) - bytes_sent;
	while (bytes_left) {
		do {
			PHP_SAFE_FD_SET(fd, &rfds);
			ret = php_select(fd+1, NULL, &rfds, NULL, &tv);
			if (ret == -1) {
				zend_string_release(payload);
				spprintf(msg, 0, "select error '%s'", strerror(errno));
				return 0;
			} else if (ret == 0) {
				zend_string_release(payload);
				spprintf(msg, 0, "select timeout %dms reached", timeout);
				return 0;
			}
		} while (!PHP_SAFE_FD_ISSET(fd, &rfds));

		if ((ret = php_stream_xport_sendto(data->stream, ZSTR_VAL(payload) + bytes_sent, bytes_left, 0, NULL, 0)) > 0) {
			bytes_left -= ret;
			bytes_sent += ret;
		}
	}

	if (!data->persistent) {
		php_stream_xport_shutdown(data->stream, SHUT_WR);
	}

	zend_string_release(payload);

	return 1;
} /* }}} */

int php_yar_socket_setopt(yar_transport_interface_t* self, long type, void *value, void *addtional) /* {{{ */ {
	return 1;
} /* }}} */

#ifdef ENABLE_EPOLL
static int php_yar_socket_set_calldata(yar_transport_interface_t *self, yar_call_data_t *calldata) /* {{{ */ {
	yar_socket_data_t *data = (yar_socket_data_t *)self->data;
	data->calldata = calldata;
	return 1;
} /* }}} */

static zend_ulong php_yar_socket_now_ms(void) /* {{{ */ {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (zend_ulong)tv.tv_sec * 1000 + (zend_ulong)tv.tv_usec / 1000;
} /* }}} */

static int php_yar_socket_fd_from_stream(php_stream *stream, int *fd_out, char **msg) /* {{{ */ {
	php_socket_t fd;
	if (FAILURE == php_stream_cast(stream, PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL, (void *)&fd, 1) || fd < 0) {
		spprintf(msg, 0, "unable to cast socket fd from stream (%s)", strerror(errno));
		return 0;
	}
	*fd_out = (int)fd;
	return 1;
} /* }}} */

/* 把 task 的 fd 挂到 epoll(one-shot)。events 是 EPOLLIN/EPOLLOUT 的位掩码。
 * one-shot:用 EPOLLONESHOT,每次触发后必须 re-arm,避免写状态空转。 */
static int php_yar_socket_multi_arm(yar_sock_multi_data_t *multi, yar_sock_multi_task_t *task, uint32_t events) /* {{{ */ {
	struct epoll_event ev;
	ev.events = events | EPOLLONESHOT;
	ev.data.ptr = task;
	if (epoll_ctl(multi->epfd, EPOLL_CTL_MOD, task->fd, &ev) == -1) {
		if (errno == ENOENT) {
			/* 还没加过,改用 ADD */
			if (epoll_ctl(multi->epfd, EPOLL_CTL_ADD, task->fd, &ev) == -1) {
				return 0;
			}
		} else {
			return 0;
		}
	}
	return 1;
} /* }}} */

/* 卸载 fd(出错/完成时)。忽略 ENOENT。 */
static void php_yar_socket_multi_disarm(yar_sock_multi_data_t *multi, int fd) /* {{{ */ {
	struct epoll_event ev;
	epoll_ctl(multi->epfd, EPOLL_CTL_DEL, fd, &ev);
} /* }}} */

/* finalize:把 task 标记 DONE,从 epoll 卸载,构造 response,调 cb。
 * status==YAR_ERR_OKEY 走成功路径(已有 response 内容),否则构造错误 response。
 * 返回:1=继续循环, -1=用户 exit(cb 返回0)需 bailout, 0=EG(exception)。 */
static int php_yar_socket_multi_finalize(yar_sock_multi_data_t *multi, yar_sock_multi_task_t *task,
	int status, yar_response_t *response, yar_concurrent_client_callback *cb) /* {{{ */ {
	int ret_code;

	if (task->state == YAR_SOCK_ST_DONE) {
		/* 幂等:timer 与 io 同时触发只生效一次 */
		if (response) {
			php_yar_response_destroy(response);
		}
		return 1;
	}
	task->state = YAR_SOCK_ST_DONE;
	php_yar_socket_multi_disarm(multi, task->fd);
	multi->pending--;

	if (status != YAR_ERR_OKEY && response == NULL) {
		response = php_yar_response_instance();
	}

	ret_code = cb(task->calldata, status, response);
	if (response) {
		php_yar_response_destroy(response);
	}

	if (UNEXPECTED(!ret_code)) {
		return -1;  /* user exit/die */
	}
	if (UNEXPECTED(EG(exception))) {
		return 0;
	}
	return 1;
} /* }}} */

static int php_yar_socket_multi_add(yar_transport_multi_interface_t *self, yar_transport_interface_t *cp) /* {{{ */ {
	yar_sock_multi_data_t *multi = (yar_sock_multi_data_t *)self->data;
	yar_socket_data_t *sdata = (yar_socket_data_t *)cp->data;
	yar_sock_multi_task_t *task;
	int fd, timeout;
	char *msg = NULL;

	if (!php_yar_socket_fd_from_stream(sdata->stream, &fd, &msg)) {
		php_error_docref(NULL, E_WARNING, "%s", msg);
		efree(msg);
		return 0;
	}

	task = ecalloc(1, sizeof(yar_sock_multi_task_t));
	task->transport = cp;
	task->calldata = sdata->calldata;
	task->fd = fd;
	task->state = YAR_SOCK_ST_CONNECTING;

	/* 发送侧字节(header+body),从 pending_out 取走 */
	task->out_len = ZSTR_LEN(sdata->pending_out);
	task->out = emalloc(task->out_len);
	memcpy(task->out, ZSTR_VAL(sdata->pending_out), task->out_len);
	task->out_sent = 0;
	zend_string_release(sdata->pending_out);
	sdata->pending_out = NULL;

	/* calldata == entry,handle 已设 entry->id = request->id */
	task->id = task->calldata ? task->calldata->id : 0;

	/* per-call 超时:option[YAR_OPT_TIMEOUT] 优先,默认 YAR_G(timeout) */
	if (sdata->calldata && sdata->calldata->options && sdata->calldata->options[YAR_OPT_TIMEOUT]) {
		timeout = (int)(zend_ulong)sdata->calldata->options[YAR_OPT_TIMEOUT];
	} else {
		timeout = (int)YAR_G(timeout);
	}
	if (timeout <= 0) {
		timeout = 5000;
	}
	task->deadline_ms = php_yar_socket_now_ms() + (zend_ulong)timeout;

	/* 挂链表头插 */
	task->next = multi->head;
	multi->head = task;
	multi->count++;
	multi->pending++;

	/* 注意:此处不 arm epoll —— multi->epfd 在 exec 时才建(add 先于 exec)。
	 * exec 会在事件循环启动前对所有未完成 task 统一 arm EPOLLOUT。 */
	return 1;
} /* }}} */

static int php_yar_socket_multi_progress(yar_sock_multi_data_t *multi, yar_sock_multi_task_t *task,
	uint32_t revents, yar_concurrent_client_callback *cb) /* {{{ */ {
	int n;
	char ebuf[256];
	unsigned elen;

	/* 错误事件:EPOLLERR 始终是硬错误(connect 失败 / 对端 RST)。
	 * EPOLLHUP 分情况:CONNECTING/SENDING 阶段收到 = 连接没建好或发送侧已断,
	 * 直接报错;READ_HEADER/READ_BODY 阶段,对端写完数据后正常 close 会在 Linux
	 * 上报 EPOLLIN|EPOLLRDHUP,但某些场景(如带排队数据的 RST / 同时关闭)可能
	 * 同时带 EPOLLHUP —— 此时先落到下面的 recv 把缓冲里的响应读出来,只在 recv
	 * 真的返回 0/错误时才按 premature close 处理,避免丢响应。 */
	if (revents & EPOLLERR) {
		int serr = 0; socklen_t sl = sizeof(serr);
		yar_response_t *r = php_yar_response_instance();
		if (task->state == YAR_SOCK_ST_CONNECTING) {
			if (getsockopt(task->fd, SOL_SOCKET, SO_ERROR, &serr, &sl) == 0 && serr) {
				elen = snprintf(ebuf, sizeof(ebuf), "connect to server failed (%s)", strerror(serr));
			} else {
				elen = snprintf(ebuf, sizeof(ebuf), "connect to server failed");
			}
		} else {
			elen = snprintf(ebuf, sizeof(ebuf), "connection broken");
		}
		php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
		return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
	}
	if ((revents & EPOLLHUP) && task->state != YAR_SOCK_ST_READ_HEADER && task->state != YAR_SOCK_ST_READ_BODY) {
		yar_response_t *r = php_yar_response_instance();
		if (task->state == YAR_SOCK_ST_CONNECTING) {
			elen = snprintf(ebuf, sizeof(ebuf), "connect to server failed");
		} else {
			elen = snprintf(ebuf, sizeof(ebuf), "connection broken");
		}
		php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
		return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
	}
	/* READ 阶段收到 EPOLLHUP:不在此处报错,落到下面的 recv 把数据读干净,
	 * recv 返回 0/错误时由各状态自行按 premature close finalize。 */

	switch (task->state) {
	case YAR_SOCK_ST_CONNECTING: {
		/* 可写 = connect 完成,必查 SO_ERROR */
		int serr = 0; socklen_t sl = sizeof(serr);
		if (getsockopt(task->fd, SOL_SOCKET, SO_ERROR, &serr, &sl) == -1 || serr) {
			elen = snprintf(ebuf, sizeof(ebuf), "connect to server failed (%s)", strerror(serr ? serr : errno));
			{
				yar_response_t *r = php_yar_response_instance();
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			}
		}
		/* 连接成功:设 TCP_NODELAY,进入 SENDING */
		{
			int one = 1;
			(void)setsockopt(task->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		}
		task->state = YAR_SOCK_ST_SENDING;
		/* 落到 SENDING(不 return,直接试发) */
	}
		/* fallthrough */
	case YAR_SOCK_ST_SENDING: {
		while (task->out_sent < task->out_len) {
			n = send(task->fd, task->out + task->out_sent, task->out_len - task->out_sent, MSG_NOSIGNAL);
			if (n > 0) {
				task->out_sent += (size_t)n;
			} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				/* 写缓冲满,re-arm EPOLLOUT */
				if (!php_yar_socket_multi_arm(multi, task, EPOLLOUT)) {
					yar_response_t *r = php_yar_response_instance();
					elen = snprintf(ebuf, sizeof(ebuf), "epoll re-arm send failed (%s)", strerror(errno));
					php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
					return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
				}
				return 1;
			} else if (n < 0 && errno == EINTR) {
				continue;
			} else {
				yar_response_t *r = php_yar_response_instance();
				elen = snprintf(ebuf, sizeof(ebuf), "send request failed (%s)", strerror(errno));
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			}
		}
		/* 全部发完,进入 READ_HEADER */
		task->state = YAR_SOCK_ST_READ_HEADER;
		task->hdr_recvd = 0;
		/* 落到 READ_HEADER 试读 */
	}
		/* fallthrough */
	case YAR_SOCK_ST_READ_HEADER: {
		while (task->hdr_recvd < sizeof(yar_header_t)) {
			n = recv(task->fd, task->hdr_buf + task->hdr_recvd, sizeof(yar_header_t) - task->hdr_recvd, 0);
			if (n > 0) {
				task->hdr_recvd += (size_t)n;
			} else if (n == 0) {
				yar_response_t *r = php_yar_response_instance();
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ZEND_STRL("server closed connection prematurely"));
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
				if (!php_yar_socket_multi_arm(multi, task, EPOLLIN)) {
					yar_response_t *r = php_yar_response_instance();
					elen = snprintf(ebuf, sizeof(ebuf), "epoll re-arm recv failed (%s)", strerror(errno));
					php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
					return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
				}
				return 1;
			} else if (errno == EINTR) {
				continue;
			} else {
				yar_response_t *r = php_yar_response_instance();
				elen = snprintf(ebuf, sizeof(ebuf), "recv header failed (%s)", strerror(errno));
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			}
		}
		/* header 收齐,parse(magic + body_len)。注意 php_yar_protocol_parse 会 in-place ntohl body_len。 */
		{
			yar_header_t *hdr;
			/* hdr_buf 是局部缓冲,parse 会改写其中 body_len 字段为 host 序 —— 拷一份再 parse,避免重复 parse 乱序 */
			char hdr_copy[sizeof(yar_header_t)];
			memcpy(hdr_copy, task->hdr_buf, sizeof(yar_header_t));
			hdr = php_yar_protocol_parse(hdr_copy);
			if (!hdr) {
				yar_response_t *r = php_yar_response_instance();
				php_yar_response_set_error(r, YAR_ERR_PROTOCOL, ZEND_STRL("malformed response header"));
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_PROTOCOL, r, cb);
			}
			if (hdr->body_len > YAR_SOCK_MULTI_MAX_BODY) {
				yar_response_t *r = php_yar_response_instance();
				elen = snprintf(ebuf, sizeof(ebuf), "response body too large %u", hdr->body_len);
				php_yar_response_set_error(r, YAR_ERR_PROTOCOL, ebuf, elen);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_PROTOCOL, r, cb);
			}
			if (hdr->body_len < YAR_SOCK_PACKAGER_TAG_LEN) {
				/* 下界:body 至少容得下 packager tag(8 字节 "PHP\0YAR_"),否则 unpack 时 strncmp 越界读 */
				yar_response_t *r = php_yar_response_instance();
				elen = snprintf(ebuf, sizeof(ebuf), "response body too short %u", hdr->body_len);
				php_yar_response_set_error(r, YAR_ERR_PROTOCOL, ebuf, elen);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_PROTOCOL, r, cb);
			}
			task->body_len = hdr->body_len;
			task->body = emalloc(task->body_len + 1);
			task->body_recvd = 0;
			task->state = YAR_SOCK_ST_READ_BODY;
		}
		/* 落到 READ_BODY 试读 */
	}
		/* fallthrough */
	case YAR_SOCK_ST_READ_BODY: {
		while (task->body_recvd < task->body_len) {
			n = recv(task->fd, task->body + task->body_recvd, task->body_len - task->body_recvd, 0);
			if (n > 0) {
				task->body_recvd += (size_t)n;
			} else if (n == 0) {
				yar_response_t *r = php_yar_response_instance();
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ZEND_STRL("server closed connection prematurely"));
				efree(task->body); task->body = NULL;
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
				if (!php_yar_socket_multi_arm(multi, task, EPOLLIN)) {
					yar_response_t *r = php_yar_response_instance();
					elen = snprintf(ebuf, sizeof(ebuf), "epoll re-arm recv body failed (%s)", strerror(errno));
					php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
					return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
				}
				return 1;
			} else if (errno == EINTR) {
				continue;
			} else {
				yar_response_t *r = php_yar_response_instance();
				elen = snprintf(ebuf, sizeof(ebuf), "recv body failed (%s)", strerror(errno));
				php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
				efree(task->body); task->body = NULL;
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_TRANSPORT, r, cb);
			}
		}
		/* body 收齐,unpack + 匹配 id,finalize_ok / finalize_error */
		{
			yar_response_t *r = php_yar_response_instance();
			char *pmsg = NULL; zval *retval, zv;
			task->body[task->body_len] = '\0';
			retval = php_yar_packager_unpack(task->body, task->body_len, &pmsg, &zv);
			if (!retval) {
				php_yar_response_set_error(r, YAR_ERR_PACKAGER, pmsg, pmsg ? strlen(pmsg) : 0);
				if (pmsg) efree(pmsg);
				efree(task->body); task->body = NULL;
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_PACKAGER, r, cb);
			}
			php_yar_response_map_retval(r, retval);
			zval_ptr_dtor(retval);
			if (pmsg) efree(pmsg);
			efree(task->body); task->body = NULL;
			/* id 匹配:server 对解析失败的请求回 id=0,放过不匹配(沿用同步 socket.c) */
			if (UNEXPECTED(r->id && (zend_ulong)r->id != task->id)) {
				php_yar_error(r, YAR_ERR_PROTOCOL, "response id mismatch, expect " ZEND_ULONG_FMT ", got " ZEND_ULONG_FMT,
					task->id, (zend_ulong)r->id);
				return php_yar_socket_multi_finalize(multi, task, YAR_ERR_PROTOCOL, r, cb);
			}
			return php_yar_socket_multi_finalize(multi, task, r->status, r, cb);
		}
	}
	default:
		/* DONE 或未知:不该到这里,忽略 */
		return 1;
	}
} /* }}} */

static int php_yar_socket_multi_timeout_for(yar_sock_multi_data_t *multi) /* {{{ */ {
	/* 取所有未完成 task 中最早 deadline 与 now 的差,钳到 >=1ms。无 task 返回 -1。 */
	yar_sock_multi_task_t *t;
	zend_ulong now = php_yar_socket_now_ms();
	zend_ulong earliest = 0; int have = 0;
	for (t = multi->head; t; t = t->next) {
		if (t->state == YAR_SOCK_ST_DONE) continue;
		if (!have || t->deadline_ms < earliest) { earliest = t->deadline_ms; have = 1; }
	}
	if (!have) return -1;
	if (earliest <= now) return 1;
	return (int)(earliest - now);
} /* }}} */

static int php_yar_socket_multi_check_timeout(yar_sock_multi_data_t *multi, yar_concurrent_client_callback *cb) /* {{{ */ {
	yar_sock_multi_task_t *t;
	zend_ulong now = php_yar_socket_now_ms();
	for (t = multi->head; t; t = t->next) {
		if (t->state == YAR_SOCK_ST_DONE) continue;
		if (now >= t->deadline_ms) {
			char ebuf[128]; unsigned elen;
			yar_response_t *r = php_yar_response_instance();
			elen = snprintf(ebuf, sizeof(ebuf), "timeout reached");
			php_yar_response_set_error(r, YAR_ERR_TRANSPORT, ebuf, elen);
			/* 传播 finalize 的真实返回值:-1=用户 exit(需 bailout),0=exception,1=继续。
			 * 不能折叠成 0,否则 exec 无法区分 bailout 与 exception。 */
			int fret = php_yar_socket_multi_finalize(multi, t, YAR_ERR_TRANSPORT, r, cb);
			if (fret <= 0) {
				return fret;
			}
		}
	}
	return 1;
} /* }}} */

static int php_yar_socket_multi_exec(yar_transport_multi_interface_t *self, yar_concurrent_client_callback *cb) /* {{{ */ {
	yar_sock_multi_data_t *multi = (yar_sock_multi_data_t *)self->data;
	struct epoll_event events[YAR_MAX_CALLS];
	int ret = 1;

	if (multi->count == 0) {
		return 1;
	}

	multi->epfd = epoll_create(YAR_MAX_CALLS);
	if (multi->epfd == -1) {
		php_error_docref(NULL, E_WARNING, "epoll_create failed (%s)", strerror(errno));
		return 0;
	}

	/* 初始回调:沿用 curl multi 的 cb(NULL, YAR_ERR_OKEY, NULL) 约定 */
	if (UNEXPECTED(!cb(NULL, YAR_ERR_OKEY, NULL))) {
		ret = -1;  /* 用户 exit/die:需 bailout */
		goto done;
	}
	if (UNEXPECTED(EG(exception))) {
		ret = 0;
		goto done;
	}

	/* add 先于 exec,add 时 multi->epfd 尚未建,故此处对所有未完成 task 统一 arm EPOLLOUT(connect 完成) */
	{
		yar_sock_multi_task_t *t;
		for (t = multi->head; t; t = t->next) {
			if (t->state != YAR_SOCK_ST_DONE) {
				if (!php_yar_socket_multi_arm(multi, t, EPOLLOUT)) {
					php_error_docref(NULL, E_WARNING, "epoll arm failed for fd %d (%s)", t->fd, strerror(errno));
				}
			}
		}
	}

	while (multi->pending > 0) {
		int wait_ms, idx, nfds;

		ret = php_yar_socket_multi_check_timeout(multi, cb);
		if (ret <= 0) {
			goto done;  /* -1:用户 exit(bailout);0:exception */
		}
		if (multi->pending == 0) break;

		wait_ms = php_yar_socket_multi_timeout_for(multi);
		if (wait_ms <= 0) {
			/* 无可等待(理论上不会,因 pending>0 必有未完成 task) */
			continue;
		}

		nfds = epoll_wait(multi->epfd, events, YAR_MAX_CALLS, wait_ms);
		if (nfds == -1) {
			if (errno == EINTR) continue;
			php_error_docref(NULL, E_WARNING, "epoll_wait error (%s)", strerror(errno));
			ret = 0;
			goto done;
		}
		if (nfds == 0) {
			/* 超时,下一轮 check_timeout 会 finalize 超时 task */
			continue;
		}

		for (idx = 0; idx < nfds; ++idx) {
			yar_sock_multi_task_t *t = (yar_sock_multi_task_t *)events[idx].data.ptr;
			if (!t || t->state == YAR_SOCK_ST_DONE) continue;
			ret = php_yar_socket_multi_progress(multi, t, events[idx].events, cb);
			if (ret <= 0) {
				goto done;  /* -1:用户 exit(bailout);0:exception */
			}
		}
	}

	ret = 1;

done:
	if (multi->epfd >= 0) {
		close(multi->epfd);
		multi->epfd = -1;
	}
	if (ret == -1) {
		/* 用户 callback 调了 exit/die:与 curl multi 一致,close 后 bailout,
		 * longjmp 出去,handle 不会拿到这个返回值(脚本终止)。 */
		self->close(self);
		zend_bailout();
	}
	return ret;
} /* }}} */

static void php_yar_socket_multi_task_free(yar_sock_multi_task_t *task) /* {{{ */ {
	if (task->fd >= 0) {
		/* php_stream 关闭由 transport->close 负责;这里不重复 close fd,
		 * 只确保 epoll 已 disarm(exec 末尾已 close epfd,无需再 disarm) */
	}
	if (task->out) efree(task->out);
	if (task->body) efree(task->body);
	if (task->transport) {
		task->transport->close(task->transport);  /* 关 php_stream + efree data/self */
	}
	efree(task);
} /* }}} */

static void php_yar_socket_multi_close(yar_transport_multi_interface_t *self) /* {{{ */ {
	yar_sock_multi_data_t *multi = (yar_sock_multi_data_t *)self->data;
	yar_sock_multi_task_t *t = multi->head;
	while (t) {
		yar_sock_multi_task_t *next = t->next;
		php_yar_socket_multi_task_free(t);
		t = next;
	}
	if (multi->epfd >= 0) {
		close(multi->epfd);
	}
	efree(multi);
	efree(self);
} /* }}} */

static yar_transport_multi_interface_t * php_yar_socket_multi_init() /* {{{ */ {
	yar_transport_multi_interface_t *multi;
	yar_sock_multi_data_t *data;

	multi = emalloc(sizeof(yar_transport_multi_interface_t));
	data = ecalloc(1, sizeof(yar_sock_multi_data_t));
	data->epfd = -1;

	multi->data  = data;
	multi->add   = php_yar_socket_multi_add;
	multi->exec  = php_yar_socket_multi_exec;
	multi->close = php_yar_socket_multi_close;
	return multi;
} /* }}} */

static yar_transport_multi_t yar_transport_socket_multi = {
	php_yar_socket_multi_init
};
#endif

yar_transport_interface_t * php_yar_socket_init() /* {{{ */ {
	yar_socket_data_t *data;
	yar_transport_interface_t *self;

	self = emalloc(sizeof(yar_transport_interface_t));
	self->data = data = ecalloc(1, sizeof(yar_socket_data_t));

	self->open   	= php_yar_socket_open;
	self->send   	= php_yar_socket_send;
	self->exec   	= php_yar_socket_exec;
	self->setopt	= php_yar_socket_setopt;
#ifdef ENABLE_EPOLL
	self->calldata 	= php_yar_socket_set_calldata;
#else
	self->calldata 	= NULL;
#endif
	self->close  	= php_yar_socket_close;

	return  self;
} /* }}} */

void php_yar_socket_destroy(yar_transport_interface_t *self) /* {{{ */ {
} /* }}} */

/* {{{ yar_transport_t yar_transport_socket
 */
const yar_transport_t yar_transport_socket = {
	"sock",
	php_yar_socket_init,
	php_yar_socket_destroy,
#ifdef ENABLE_EPOLL
	&yar_transport_socket_multi
#else
	NULL
#endif
}; /* }}} */

/*
 * Local variables:
 * tab-width: 4
 * c-basic-offset: 4
 * End:
 * vim600: noet sw=4 ts=4 fdm=marker
 * vim<600: noet sw=4 ts=4
 */
