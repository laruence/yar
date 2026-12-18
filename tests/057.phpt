--TEST--
Yar_Concurrent_Client boundary conditions
--CREDITS--
Jarvis (AI assistant to Laruence)
--SKIPIF--
<?php
if (!extension_loaded("yar")) {
    print "skip";
}
?>
--FILE--
<?php
// NOTE: loop() with no calls returns TRUE. reset() with empty list returns TRUE.
//       call() validates URI (must not be empty) and method, and accepts the
//       http/https/tcp/unix schemes (tcp/unix go through the socket multi path).

/* loop() with no calls queued returns TRUE immediately */
var_dump(Yar_Concurrent_Client::loop());

/* reset() with empty list returns TRUE */
var_dump(Yar_Concurrent_Client::reset());

/* call() with empty URI triggers warning, returns NULL (not FALSE) */
$r = Yar_Concurrent_Client::call("", "test");
var_dump($r);

/* call() with tcp:// URI is now accepted (socket multi transport) and
   returns a sequence number; clean it up so loop() stays a no-op below */
$r = Yar_Concurrent_Client::call("tcp://localhost/", "test");
var_dump($r);
Yar_Concurrent_Client::reset();

/* call() with an unsupported scheme triggers warning, returns NULL */
$r = Yar_Concurrent_Client::call("ftp://localhost/", "test");
var_dump($r);

/* call() with empty method triggers warning */
$r = Yar_Concurrent_Client::call("http://localhost/", "");
var_dump($r);

/* clean up: reset any queued calls from valid attempts */
Yar_Concurrent_Client::reset();

?>
--CLEAN--
<?php
include 'yar.inc';
yar_server_cleanup();
?>
--EXPECTF--
bool(true)
bool(true)

Warning: Yar_Concurrent_Client::call(): first parameter is expected to be a valid rpc server uri in %s057.php on line %d
NULL
int(1)

Warning: Yar_Concurrent_Client::call(): unsupported protocol, only http/https/tcp/unix is supported in concurrent client in %s057.php on line %d
NULL

Warning: Yar_Concurrent_Client::call(): second parameter is expected to be a valid rpc api name in %s057.php on line %d
NULL
