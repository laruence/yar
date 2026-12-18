--TEST--
Yar_Concurrent_Client HTTP regression - curl multi unchanged
--SKIPIF--
<?php
if (!extension_loaded("yar")) {
    print "skip";
}
?>
--FILE--
<?php
include "yar.inc";

yar_server_start();

$results = array();

function cb($return, $callinfo) {
    global $results;
    if ($callinfo) {
        $results[(int)$callinfo["sequence"]] = $return;
    }
}

/* 纯 HTTP 并发:首 entry scheme=http → factory=curl,走原有 curl_multi 路径 */
Yar_Concurrent_Client::call(YAR_API_ADDRESS, "normal", array("uid-1", "1.0"));
Yar_Concurrent_Client::call(YAR_API_ADDRESS, "normal", array("uid-2", "2.0"));

Yar_Concurrent_Client::loop("cb");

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
1: string(3) "1.0"
2: string(3) "2.0"
