--TEST--
Check for yar concurrent client with tcp rpc
--SKIPIF--
<?php
if (!extension_loaded("yar")) {
    print "skip";
} else {
    /* 并发 TCP 依赖 --enable-epoll 编译的 socket multi 接口;未编译时 loop()
     * 在连网前即抛 "...requires ... --enable-epoll"。探测之并 skip,使未带
     * --enable-epoll 的构建(如 Windows、或默认 configure)不报 FAIL。 */
    Yar_Concurrent_Client::call("tcp://127.0.0.1:1", "p", array());
    try {
        Yar_Concurrent_Client::loop();
        Yar_Concurrent_Client::reset();
    } catch (Yar_Client_Transport_Exception $e) {
        Yar_Concurrent_Client::reset();
        if (strpos($e->getMessage(), "--enable-epoll") !== false) {
            print "skip: yar built without --enable-epoll";
        }
    }
}
?>
--INI--
yar.packager=php
--FILE--
<?php
include "yar.inc";

yar_tcp_server_start();

$results = array();

function callback($return, $callinfo) {
    global $results;
    if ($callinfo) {
        $results[(int)$callinfo["sequence"]] = $return;
    }
}

Yar_Concurrent_Client::call(YAR_TCP_ADDRESS, "pow", array(2, 3));
Yar_Concurrent_Client::call(YAR_TCP_ADDRESS, "pow", array(3, 2));

Yar_Concurrent_Client::loop("callback");

ksort($results);
foreach ($results as $seq => $val) {
    echo "$seq: ";
    var_dump($val);
}
--CLEAN--
<?php
include 'yar.inc';
yar_server_cleanup();
?>
--EXPECTF--
1: int(8)
2: int(9)
