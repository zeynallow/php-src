--TEST--
json_decode() of strings mixing plain text, multibyte characters and escapes
--FILE--
<?php
$parts = [
    ['a', 'a'], [' ', ' '], ['plain text of more than sixteen bytes', 'plain text of more than sixteen bytes'],
    ["\u{e9}", "\u{e9}"], ["\u{43f}\u{440}\u{438}", "\u{43f}\u{440}\u{438}"], ["\u{65e5}\u{672c}", "\u{65e5}\u{672c}"], ["\u{1f600}", "\u{1f600}"],
    ['\n', "\n"], ['\"', '"'], ['\\\\', '\\'], ['\/', '/'], ['\t', "\t"], ['\b', "\x08"], ['\f', "\f"], ['\r', "\r"],
    ['\u0041', 'A'], ['\u0000', "\0"], ['\u00e9', "\u{e9}"], ['\u07FF', "\u{7ff}"], ['\u0800', "\u{800}"],
    ['\ud7ff', "\u{d7ff}"], ['\uE000', "\u{e000}"], ['\ud83d\ude00', "\u{1f600}"],
];
$bad = 0;
foreach ($parts as $a) {
    foreach ($parts as $b) {
        foreach ($parts as $c) {
            foreach (['', str_repeat('x', 15)] as $pad) {
                $json = '"' . $pad . $a[0] . $b[0] . $c[0] . '"';
                $bad += json_decode($json) !== $pad . $a[1] . $b[1] . $c[1];
            }
        }
    }
}
var_dump($bad);

$invalid = [
    'overlong 2' => "\xc1\xbf", 'overlong 3' => "\xe0\x9f\xbf", 'surrogate' => "\xed\xa0\x80", 'overlong 4' => "\xf0\x8f\xbf\xbf",
    'too large' => "\xf4\x90\x80\x80", 'lone tail' => "\x80", 'cut 2' => "\xc3", 'cut 3' => "\xe2\x82",
    'lone high' => '\ud800', 'lone low' => '\udc00', 'short' => '\u12', 'not hex' => '\u12g4', 'unknown' => '\x', 'control' => "\x1f",
];
foreach ($invalid as $name => $bytes) {
    $codes = [];
    foreach (['', "\u{e9}", "\u{65e5}", '\u0041', str_repeat('x', 16)] as $before) {
        foreach (['', "\u{e9}\u{e9}", "\u{65e5}\u{65e5}", 'xx'] as $after) {
            json_decode('"' . $before . $bytes . $after . '"');
            $codes[json_last_error()] = true;
        }
    }
    echo $name, ': ', implode(',', array_keys($codes)), "\n";
}
?>
--EXPECT--
int(0)
overlong 2: 5
overlong 3: 5
surrogate: 5
overlong 4: 5
too large: 5
lone tail: 5
cut 2: 5
cut 3: 5
lone high: 10
lone low: 10
short: 4
not hex: 4
unknown: 4
control: 3
