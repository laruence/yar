--TEST--
Yar_Concurrent_Client TCP multi - connect failure isolation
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

$ok = array();
$failed = 0;

function cb($return, $callinfo) {
    global $ok;
    if ($callinfo) {
        $ok[] = $return;
    }
}

function ecb($type, $error, $callinfo) {
    global $failed;
    if ($callinfo) {
        $failed++;
    }
}

/* bad port: 1 号端口几乎必然没人监听 → connect 失败(RST,立即)。
 * open() 在 handle 阶段同步失败并抛 Yar_Client_Transport_Exception,
 * loop() 不会执行到 epoll 事件循环。
 *
 * 带 YAR_OPT_TIMEOUT option:open() 失败路径需销毁已构建的 request
 * (否则每轮泄漏 request+method+parameters 拷贝),并保留 entry->options
 * 交由 reset() 析构释放(spprintf 不会释放 *err_msg 原值)。此用例
 * 同时覆盖 options 析构,确保 connect 失败不泄漏。 */
Yar_Concurrent_Client::call("tcp://127.0.0.1:1", "pow", array(1, 1), "cb", "ecb", array(YAR_OPT_TIMEOUT => 1000));
/* 两个正常 call */
Yar_Concurrent_Client::call(YAR_TCP_ADDRESS, "str_echo", array("ok-1"));
Yar_Concurrent_Client::call(YAR_TCP_ADDRESS, "str_echo", array("ok-2"));

try {
    Yar_Concurrent_Client::loop("cb", "ecb");
} catch (Yar_Client_Transport_Exception $e) {
    echo "caught: " . $e->getMessage() . "\n";
}

sort($ok);
foreach ($ok as $v) { var_dump($v); }
echo "failed: $failed\n";
--CLEAN--
<?php
include 'yar.inc';
yar_server_cleanup();
?>
--EXPECTF--
caught: Unable to connect to tcp://127.0.0.1:1 (%s)
failed: 0
