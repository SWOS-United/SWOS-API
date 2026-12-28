<?php
// SWOS Galore: a shared highlight's file, into highlights/<username>/<file>.
// Called by the game after galoreapi_v15.php's upsert_hil_data has listed it:
//   POST highlights/upload_hil.php?username=<name>, multipart field "myFile".
//
// Only a .HIL file with a plain name, only into that player's own folder, and the answer says
// whether it was saved: 200 saved, 4xx refused, 500 not saved. (The old script answered 200
// whatever happened, so a failed save still showed as shared, with nothing to download.)

header('Content-Type: text/plain; charset=utf-8');

function fail($code, $why)
{
    http_response_code($code);
    error_log('upload_hil.php: ' . $why);
    exit($why);
}

if ($_SERVER['REQUEST_METHOD'] !== 'POST')
    fail(405, 'POST only');

// The player: any printable ASCII character (names on the site have spaces and # @ ! $ * . too),
// 1-32 long, but no folder in it: no / or \, no "..", never starting with a dot or a space.
$username = isset($_GET['username']) ? (string)$_GET['username'] : '';
if (!preg_match('/\A[\x21-\x2D\x30-\x5B\x5D-\x7E][\x20-\x2E\x30-\x5B\x5D-\x7E]{0,31}\z/', $username) || strpos($username, '..') !== false)
    fail(400, 'bad username');

// One folder per player, in small letters, however the game sends the name (Razor, RAZOR, razor).
// galoreapi_v15.php must store the name the same way: the game downloads from the name in the list.
$username = strtolower($username);

if (!isset($_FILES['myFile']) || !is_array($_FILES['myFile']))
    fail(400, 'no file');
$f = $_FILES['myFile'];

if ($f['error'] !== UPLOAD_ERR_OK) {
    $errors = array(
        UPLOAD_ERR_INI_SIZE   => 'larger than upload_max_filesize (' . ini_get('upload_max_filesize') . ')',
        UPLOAD_ERR_FORM_SIZE  => 'larger than the form allows',
        UPLOAD_ERR_PARTIAL    => 'only partly received',
        UPLOAD_ERR_NO_FILE    => 'no file',
        UPLOAD_ERR_NO_TMP_DIR => 'the server has no temporary folder',
        UPLOAD_ERR_CANT_WRITE => 'the server could not write the temporary file',
        UPLOAD_ERR_EXTENSION  => 'stopped by a PHP extension',
    );
    $why = isset($errors[$f['error']]) ? $errors[$f['error']] : 'upload error ' . $f['error'];
    fail($f['error'] === UPLOAD_ERR_INI_SIZE ? 413 : 500, 'upload failed: ' . $why);
}

// The file: a plain name ending in .HIL (any case), letters, digits, space, _ . -, at most 100
// long. Never a path, never another extension, so nothing here can be run as code.
$name = (string)$f['name'];
if (!preg_match('/^[A-Za-z0-9_\-][A-Za-z0-9 _.\-]{0,95}\.[Hh][Ii][Ll]$/', $name) || strpos($name, '..') !== false)
    fail(400, 'bad file name');

// A highlight file is a few hundred KB: refuse empty ones and anything far too big.
$size = (int)$f['size'];
if ($size < 64 || $size > 8 * 1024 * 1024)
    fail(413, 'bad file size');

if (!is_uploaded_file($f['tmp_name']))
    fail(400, 'not an upload');

$base = __DIR__;                                 // this script lives in swos2020/highlights/
$dir  = $base . '/' . $username;
if (!is_dir($dir) && !mkdir($dir, 0755) && !is_dir($dir))
    fail(500, 'could not make the folder ' . $username . ' (is highlights/ writable by the web server?)');
if (!is_writable($dir))
    fail(500, 'the folder ' . $username . ' is not writable by the web server');

// Belt and braces: the folder we write into must really be inside highlights/.
$real = realpath($dir);
if ($real === false || strpos($real . '/', realpath($base) . '/') !== 0 || $real === realpath($base))
    fail(400, 'bad folder');

$dest = $real . '/' . $name;
if (!move_uploaded_file($f['tmp_name'], $dest))
    fail(500, 'could not save the file (disk full, or the folder not writable?)');
@chmod($dest, 0644);

http_response_code(200);
echo 'ok';
