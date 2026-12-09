<?php
$mode = $_SERVER['HTTP_X_CORPUS_CASE'];
$worker = getmypid();

function reply(array $result): never {
    echo json_encode(['worker' => getmypid(), 'result' => $result], JSON_THROW_ON_ERROR);
    exit;
}

if ($mode === 'health') {
    reply(['health' => true]);
}

// The stock parser's warnings are part of the differential result.
$warnings = [];
set_error_handler(static function (int $number) use (&$warnings): bool {
    $warnings[] = $number;
    return true;
});

function input_record(array $fields, array $files): array {
    $record = [];
    foreach ($files as $key => $file) {
        $record[$key] = [
            'name' => base64_encode(serialize($file['name'])),
            'size' => $file['size'],
            'error' => $file['error'],
        ];
    }
    return [base64_encode(serialize($fields)), $record];
}

$result = [];
try {
    switch ($mode) {
        case 'input':
            $result['input'] = [input_record($_GET, []), input_record($_COOKIE, []), input_record($_POST, $_FILES)];
            break;
        case 'explicit':
            $before = [$_POST, $_FILES];
            try {
                [$post, $files] = request_parse_body();
                $result['input'] = input_record($post, $files);
            } finally {
                $result['same_superglobals'] = $before === [$_POST, $_FILES];
            }
            break;
        case 'deserialize':
            $object = unserialize(file_get_contents('php://input'));
            $result['data'] = base64_encode(serialize($object));
            break;
        case 'session_decode':
        case 'session_write':
            ini_set('session.serialize_handler', $_SERVER['HTTP_X_CORPUS_SERIALIZER']);
            session_id('fixture');
            if (!session_start()) {
                reply(['session_start_failed' => true]);
            }
            if ($mode === 'session_decode') {
                $_SESSION = ['before' => 'kept'];
                try {
                    $result['decoded'] = session_decode(file_get_contents('php://input'));
                } finally {
                    $result['session'] = base64_encode(serialize($_SESSION));
                }
            } else {
                $value = json_decode(file_get_contents('php://input'), true, flags: JSON_THROW_ON_ERROR);
                $_SESSION = ['value' => $value === 'make-object' ? (object) ['n' => 3] : $value];
                $result['saved'] = session_write_close();
            }
            break;
    }
} catch (SuhosinNg\Violation $error) {
    $result['policy'] = [$error->ruleId, $error->reason];
} catch (RequestParseBodyException $error) {
    $result['native_parse_error'] = get_class($error);
} finally {
    if (session_status() === PHP_SESSION_ACTIVE) {
        session_abort();
    }
}
$result['warnings'] = $warnings;
reply($result);
