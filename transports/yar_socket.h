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
  +----------------------------------------------------------------------+
  | Author:  Xinchen Hui   <laruence@php.net>                            |
  +----------------------------------------------------------------------+
*/

/* $Id$ */

#ifndef YAR_SOCKET_TRANSPORT_H
#define YAR_SOCKET_TRANSPORT_H

#include "php.h"
#include "php_streams.h"
#include "yar_transport.h" /* for yar_call_data_t */

typedef struct _yar_socket_data_t {
	char persistent;
	php_stream *stream;
	yar_call_data_t *calldata;    /* multi: set_calldata stores, add reads */
	zend_string *pending_out;     /* multi: packed header+body, add consumes */
} yar_socket_data_t;

#endif /* YAR_SOCKET_TRANSPORT_H */
