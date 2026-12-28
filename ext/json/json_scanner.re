/*
  +----------------------------------------------------------------------+
  | Copyright © The PHP Group and Contributors.                          |
  +----------------------------------------------------------------------+
  | This source file is subject to the Modified BSD License that is      |
  | bundled with this package in the file LICENSE, and is available      |
  | through the World Wide Web at <https://www.php.net/license/>.        |
  |                                                                      |
  | SPDX-License-Identifier: BSD-3-Clause                                |
  +----------------------------------------------------------------------+
  | Author: Jakub Zelenka <bukka@php.net>                                |
  +----------------------------------------------------------------------+
*/

#include "php.h"
#include "php_json_scanner.h"
#include "php_json_scanner_defs.h"
#include "php_json_parser.h"
#include "json_parser.tab.h"
#include "zend_bitset.h"

#ifdef __SSE2__
# include <emmintrin.h>
#endif

#define	YYCTYPE     php_json_ctype
#define	YYCURSOR    s->cursor
#define	YYLIMIT     s->limit
#define	YYMARKER    s->marker
#define	YYCTXMARKER s->ctxmarker

#define YYGETCONDITION()        s->state
#define YYSETCONDITION(yystate) s->state = yystate

#define	YYFILL(n)

#define PHP_JSON_CONDITION_SET(condition) YYSETCONDITION(yyc##condition)
#define PHP_JSON_CONDITION_GOTO(condition) goto yyc_##condition
#define PHP_JSON_CONDITION_SET_AND_GOTO(condition) \
	PHP_JSON_CONDITION_SET(condition); \
	PHP_JSON_CONDITION_GOTO(condition)
/* Take what the first string pass can check without the state machine, then (re)enter it unless the
 * string ends there. */
#define PHP_JSON_CONDITION_GOTO_STR_P1() \
	do { \
		s->cursor = php_json_skip_plain_string_bytes(s->cursor, s->limit); \
		if (s->cursor < s->limit && (*s->cursor >= 0x80 || *s->cursor == '\\')) { \
			php_json_scanner_check_string(s); \
		} \
		if (EXPECTED(s->cursor < s->limit && *s->cursor == '"')) { \
			s->cursor++; \
			goto string_end; \
		} \
		PHP_JSON_CONDITION_GOTO(STR_P1); \
	} while (0)


#define PHP_JSON_SCANNER_COPY_ESC() php_json_scanner_copy_string(s, 0)
#define PHP_JSON_SCANNER_COPY_UTF() php_json_scanner_copy_string(s, 5)
#define PHP_JSON_SCANNER_COPY_UTF_SP() php_json_scanner_copy_string(s, 11)

#define PHP_JSON_INT_MAX_LENGTH (MAX_LENGTH_OF_LONG - 1)

#define PHP_JSON_TOKEN_LENGTH() ((size_t) (s->cursor - s->token))

static void php_json_scanner_copy_string(php_json_scanner *s, size_t esc_size)
{
	size_t len = (size_t)(s->cursor - s->str_start - esc_size - 1);
	if (len) {
		memcpy(s->pstr, s->str_start, len);
		s->pstr += len;
	}
}

/* Returns a pointer to the first byte at or after p (and before limit) that is not printable
 * ASCII other than '"' and '\\'. Those are the only bytes the first string pass has to look
 * at; everything else is accepted as is. */
static zend_always_inline php_json_ctype *php_json_skip_plain_string_bytes(
		php_json_ctype *p, const php_json_ctype *limit)
{
	/* Nothing to skip when the next byte already needs the state machine, e.g. in escape-heavy
	 * strings. Avoids the vector setup there. */
	if (p >= limit || *p < 0x20 || *p >= 0x80 || *p == '"' || *p == '\\') {
		return p;
	}
#ifdef __SSE2__
	const __m128i quote = _mm_set1_epi8('"');
	const __m128i backslash = _mm_set1_epi8('\\');
	/* As signed bytes, both control characters (< 0x20) and non-ASCII bytes (>= 0x80) are < 0x20. */
	const __m128i ctrl_or_high = _mm_set1_epi8(0x20);

	while (limit - p >= 16) {
		const __m128i chunk = _mm_loadu_si128((const __m128i *) p);
		const __m128i special = _mm_or_si128(
			_mm_or_si128(_mm_cmpeq_epi8(chunk, quote), _mm_cmpeq_epi8(chunk, backslash)),
			_mm_cmpgt_epi8(ctrl_or_high, chunk));
		const int mask = _mm_movemask_epi8(special);
		if (mask) {
			return p + zend_ulong_ntz((zend_ulong) mask);
		}
		p += 16;
	}
#endif
	while (p < limit && *p >= 0x20 && *p < 0x80 && *p != '"' && *p != '\\') {
		p++;
	}
	return p;
}

/* The same for a string that passed the first pass, where only '"' and '\\' matter. */
static zend_always_inline const php_json_ctype *php_json_skip_valid_string_bytes(
		const php_json_ctype *p, const php_json_ctype *limit)
{
#ifdef __SSE2__
	const __m128i quote = _mm_set1_epi8('"');
	const __m128i backslash = _mm_set1_epi8('\\');

	while (limit - p >= 16) {
		const __m128i chunk = _mm_loadu_si128((const __m128i *) p);
		const int mask = _mm_movemask_epi8(
			_mm_or_si128(_mm_cmpeq_epi8(chunk, quote), _mm_cmpeq_epi8(chunk, backslash)));
		if (mask) {
			return p + zend_ulong_ntz((zend_ulong) mask);
		}
		p += 16;
	}
#endif
	while (*p != '"' && *p != '\\') {
		p++;
	}
	return p;
}

static int php_json_hex_to_int(unsigned char code)
{
	if (code >= '0' && code <= '9') {
		return code - '0';
	} else if (code >= 'A' && code <= 'F') {
		return code - ('A' - 10);
	} else if (code >= 'a' && code <= 'f') {
		return code - ('a' - 10);
	} else {
		/* this should never happened (just to suppress compiler warning) */
		return -1;
	}
}

static int php_json_ucs2_to_int_ex(php_json_scanner *s, int size, int start)
{
	int i, code = 0;
	php_json_ctype *pc = s->cursor - start;
	for (i = 0; i < size; i++) {
		code |= php_json_hex_to_int(*(pc--)) << (i * 4);
	}
	return code;
}

static int php_json_ucs2_to_int(php_json_scanner *s, int size)
{
	return php_json_ucs2_to_int_ex(s, size, 1);
}

/* Value of the four hexadecimal digits at p, or a negative number if they are not all digits */
static zend_always_inline int php_json_hex4_to_int(const php_json_ctype *p)
{
#define X16 -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
	static const signed char hex[256] = {
		X16, X16, X16,
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, -1, -1, -1, -1, -1, -1,
		-1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
		X16,
		-1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
		X16, X16, X16, X16, X16, X16, X16, X16, X16
	};
#undef X16
	const int a = hex[p[0]], b = hex[p[1]], c = hex[p[2]], d = hex[p[3]];

	if (UNEXPECTED((a | b | c | d) < 0)) {
		return -1;
	}
	return (a << 12) | (b << 8) | (c << 4) | d;
}

#define PHP_JSON_READ_4(p) \
	(((uint32_t) (p)[0] << 24) | ((uint32_t) (p)[1] << 16) | ((uint32_t) (p)[2] << 8) | (p)[3])

/* First string pass: move the cursor over everything that is valid and simple. It stops in front of
 * whatever is left to the state machine: the closing quote, errors and escaped surrogates. */
static zend_never_inline void php_json_scanner_check_string(php_json_scanner *s)
{
	php_json_ctype *p = s->cursor;
	const php_json_ctype *limit = s->limit;

	/* The string is followed by a NUL byte, so four bytes can be read when there are three left. */
	while (limit - p >= 3) {
		if (*p >= 0x80) {
			uint32_t bytes = PHP_JSON_READ_4(p);
			if ((bytes & 0xe0c00000) == 0xc0800000) {
				/* Two byte characters, two at a time where possible. 0xc0 and 0xc1 are invalid. */
				do {
					if (UNEXPECTED(!(bytes & 0x1e000000))) {
						goto done;
					}
					if ((bytes & 0x0000e0c0) != 0x0000c080 || !(bytes & 0x00001e00)) {
						p += 2;
						break;
					}
					p += 4;
					if (limit - p < 3) {
						break;
					}
					bytes = PHP_JSON_READ_4(p);
				} while ((bytes & 0xe0c00000) == 0xc0800000);
			} else if ((bytes & 0xf0c0c000) == 0xe0808000) {
				/* Three byte characters. Overlong forms and surrogates are invalid. */
				do {
					const uint32_t range = bytes & 0x0f200000;
					if (UNEXPECTED(range == 0 || range == 0x0d200000)) {
						goto done;
					}
					p += 3;
					if (limit - p < 3) {
						break;
					}
					bytes = PHP_JSON_READ_4(p);
				} while ((bytes & 0xf0c0c000) == 0xe0808000);
			} else if ((bytes & 0xf8c0c0c0) == 0xf0808080) {
				/* Four byte characters from U+10000 to U+10FFFF */
				do {
					const uint32_t range = bytes & 0x07300000;
					if (UNEXPECTED(range == 0 || range > 0x04000000 || limit - p < 4)) {
						goto done;
					}
					p += 4;
					if (limit - p < 3) {
						break;
					}
					bytes = PHP_JSON_READ_4(p);
				} while ((bytes & 0xf8c0c0c0) == 0xf0808080);
			} else {
				break;
			}
		} else if (*p == '\\') {
			if (p[1] != 'u') {
				if (p[1] != '"' && p[1] != '/' && p[1] != '\\' && p[1] != 'n' && p[1] != 'r'
						&& p[1] != 't' && p[1] != 'b' && p[1] != 'f') {
					break;
				}
				s->str_esc++;
				p = php_json_skip_plain_string_bytes(p + 2, limit);
				continue;
			}
			if (limit - p < 6) {
				break;
			}
			const int code = php_json_hex4_to_int(p + 2);
			if (code < 0 || (code & 0xf800) == 0xd800) {
				break;
			}
			s->str_esc += code < 0x80 ? 5 : (code < 0x800 ? 4 : 3);
			p += 6;
		} else if (*p == '"' || *p < 0x20) {
			break;
		} else {
			p = php_json_skip_plain_string_bytes(p + 1, limit);
		}
	}
done:
	s->cursor = p;
}

/* Second string pass for a string without invalid UTF-8: copy it to dst and decode the escapes, all
 * of which the first pass has checked. Leaves the cursor behind the closing quote. */
static void php_json_scanner_decode_string(php_json_scanner *s, php_json_ctype *dst)
{
	const php_json_ctype *p = s->str_start;

	while (true) {
		if (*p != '\\') {
			const php_json_ctype *start = p;
			p = php_json_skip_valid_string_bytes(p, s->limit);
			const size_t len = p - start;
			if (len < 8) {
				for (size_t i = 0; i < len; i++) {
					dst[i] = start[i];
				}
			} else {
				memcpy(dst, start, len);
			}
			dst += len;
			if (*p == '"') {
				break;
			}
		}
		if (p[1] == 'u') {
			unsigned int code = php_json_hex4_to_int(p + 2);
			p += 6;
			if (code < 0x80) {
				*dst++ = (php_json_ctype) code;
			} else if (code < 0x800) {
				*dst++ = (php_json_ctype) (0xc0 | (code >> 6));
				*dst++ = (php_json_ctype) (0x80 | (code & 0x3f));
			} else if ((code & 0xf800) != 0xd800) {
				*dst++ = (php_json_ctype) (0xe0 | (code >> 12));
				*dst++ = (php_json_ctype) (0x80 | ((code >> 6) & 0x3f));
				*dst++ = (php_json_ctype) (0x80 | (code & 0x3f));
			} else {
				code = 0x10000 + ((code & 0x3ff) << 10) + (php_json_hex4_to_int(p + 2) & 0x3ff);
				p += 6;
				*dst++ = (php_json_ctype) (0xf0 | (code >> 18));
				*dst++ = (php_json_ctype) (0x80 | ((code >> 12) & 0x3f));
				*dst++ = (php_json_ctype) (0x80 | ((code >> 6) & 0x3f));
				*dst++ = (php_json_ctype) (0x80 | (code & 0x3f));
			}
		} else {
			switch (p[1]) {
				case 'b': *dst++ = '\b'; break;
				case 'f': *dst++ = '\f'; break;
				case 'n': *dst++ = '\n'; break;
				case 'r': *dst++ = '\r'; break;
				case 't': *dst++ = '\t'; break;
				default:
					ZEND_ASSERT(p[1] == '"' || p[1] == '\\' || p[1] == '/');
					*dst++ = p[1];
			}
			p += 2;
		}
	}
	s->cursor = (php_json_ctype *) p + 1;
}

void php_json_scanner_init(php_json_scanner *s, const char *str, size_t str_len, int options)
{
	s->cursor = (php_json_ctype *) str;
	s->limit = (php_json_ctype *) str + str_len;
	s->options = options;
	s->line = 1;
	s->line_start = (php_json_ctype *) str;
	PHP_JSON_CONDITION_SET(JS);
}

int php_json_scan(php_json_scanner *s)
{
	ZVAL_NULL(&s->value);

std:
	s->token = s->cursor;

/*!re2c
	re2c:indent:top = 1;
	re2c:yyfill:enable = 0;

	DIGIT   = [0-9] ;
	DIGITNZ = [1-9] ;
	UINT    = "0" | ( DIGITNZ DIGIT* ) ;
	INT     = "-"? UINT ;
	HEX     = DIGIT | [a-fA-F] ;
	HEXNZ   = DIGITNZ | [a-fA-F] ;
	HEX7    = [0-7] ;
	HEXC    = DIGIT | [a-cA-C] ;
	FLOAT   = INT "." DIGIT+ ;
	EXP     = ( INT | FLOAT ) [eE] [+-]? DIGIT+ ;
	NL      = "\r"? "\n" ;
	WS      = [ \t\r]+ ;
	EOI     = "\000";
	CTRL    = [\x00-\x1F] ;
	UTF8T   = [\x80-\xBF] ;
	UTF8_1  = [\x00-\x7F] ;
	UTF8_2  = [\xC2-\xDF] UTF8T ;
	UTF8_3A = "\xE0" [\xA0-\xBF] UTF8T ;
	UTF8_3B = [\xE1-\xEC] UTF8T{2} ;
	UTF8_3C = "\xED" [\x80-\x9F] UTF8T ;
	UTF8_3D = [\xEE-\xEF] UTF8T{2} ;
	UTF8_3  = UTF8_3A | UTF8_3B | UTF8_3C | UTF8_3D ;
	UTF8_4A = "\xF0"[\x90-\xBF] UTF8T{2} ;
	UTF8_4B = [\xF1-\xF3] UTF8T{3} ;
	UTF8_4C = "\xF4" [\x80-\x8F] UTF8T{2} ;
	UTF8_4  = UTF8_4A | UTF8_4B | UTF8_4C ;
	UTF8    = UTF8_1 | UTF8_2 | UTF8_3 | UTF8_4 ;
	ANY     = [^] ;
	ESCPREF = "\\" ;
	ESCSYM  = ( "\"" | "\\" | "/" | [bfnrt] ) ;
	ESC     = ESCPREF ESCSYM ;
	UTFSYM  = "u" ;
	UTFPREF = ESCPREF UTFSYM ;
	UCS2    = UTFPREF HEX{4} ;
	UTF16_1 = UTFPREF "00" HEX7 HEX ;
	UTF16_2 = UTFPREF "0" HEX7 HEX{2} ;
	UTF16_3 = UTFPREF ( ( ( HEXC | [efEF] ) HEX ) | ( [dD] HEX7 ) ) HEX{2} ;
	UTF16_4 = UTFPREF [dD] [89abAB] HEX{2} UTFPREF [dD] [c-fC-F] HEX{2} ;

	<JS>"{"                  { return '{'; }
	<JS>"}"                  { return '}'; }
	<JS>"["                  { return '['; }
	<JS>"]"                  { return ']'; }
	<JS>":"                  { return ':'; }
	<JS>","                  { return ','; }
	<JS>"null"               {
		ZVAL_NULL(&s->value);
		return PHP_JSON_T_NUL;
	}
	<JS>"true"               {
		ZVAL_TRUE(&s->value);
		return PHP_JSON_T_TRUE;
	}
	<JS>"false"              {
		ZVAL_FALSE(&s->value);
		return PHP_JSON_T_FALSE;
	}
	<JS>INT                  {
		bool bigint = 0, negative = s->token[0] == '-';
		size_t digits = PHP_JSON_TOKEN_LENGTH();
		digits -= negative;
		if (digits >= PHP_JSON_INT_MAX_LENGTH) {
			if (digits == PHP_JSON_INT_MAX_LENGTH) {
				int cmp = strncmp((char *) (s->token + negative), LONG_MIN_DIGITS, PHP_JSON_INT_MAX_LENGTH);
				if (!(cmp < 0 || (cmp == 0 && negative))) {
					bigint = 1;
				}
			} else {
				bigint = 1;
			}
		}
		if (!bigint) {
			ZVAL_LONG(&s->value, ZEND_STRTOL((char *) s->token, NULL, 10));
			return PHP_JSON_T_INT;
		} else if (s->options & PHP_JSON_BIGINT_AS_STRING) {
			ZVAL_STRINGL(&s->value, (char *) s->token, (size_t)(s->cursor - s->token));
			return PHP_JSON_T_STRING;
		} else {
			ZVAL_DOUBLE(&s->value, zend_strtod((char *) s->token, NULL));
			return PHP_JSON_T_DOUBLE;
		}
	}
	<JS>FLOAT|EXP            {
		ZVAL_DOUBLE(&s->value, zend_strtod((char *) s->token, NULL));
		return PHP_JSON_T_DOUBLE;
	}
	<JS>NL                   {
		s->line++;
		s->line_start = s->cursor;
		goto std;
	}
	<JS>WS                   { goto std; }
	<JS>EOI                  {
		if (s->limit < s->cursor) {
			return PHP_JSON_T_EOI;
		} else {
			s->errcode = PHP_JSON_ERROR_CTRL_CHAR;
			return PHP_JSON_T_ERROR;
		}
	}
	<JS>["]                  {
		s->str_start = s->cursor;
		s->str_esc = 0;
		s->utf8_invalid = 0;
		s->utf8_invalid_count = 0;
		PHP_JSON_CONDITION_SET(STR_P1);
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<JS>CTRL                 {
		s->errcode = PHP_JSON_ERROR_CTRL_CHAR;
		return PHP_JSON_T_ERROR;
	}
	<JS>UTF8                 {
		s->errcode = PHP_JSON_ERROR_SYNTAX;
		return PHP_JSON_T_ERROR;
	}
	<JS>ANY                  {
		s->errcode = PHP_JSON_ERROR_UTF8;
		return PHP_JSON_T_ERROR;
	}
	<STR_P1>EOI             {
		if (s->limit < s->cursor) {
			s->errcode = PHP_JSON_ERROR_SYNTAX;
		} else {
			s->errcode = PHP_JSON_ERROR_CTRL_CHAR;
		}
		return PHP_JSON_T_ERROR;
	}
	<STR_P1>CTRL             {
		s->errcode = PHP_JSON_ERROR_CTRL_CHAR;
		return PHP_JSON_T_ERROR;
	}
	<STR_P1>UTF16_1          {
		s->str_esc += 5;
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<STR_P1>UTF16_2          {
		s->str_esc += 4;
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<STR_P1>UTF16_3          {
		s->str_esc += 3;
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<STR_P1>UTF16_4          {
		s->str_esc += 8;
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<STR_P1>UCS2             {
		s->errcode = PHP_JSON_ERROR_UTF16;
		return PHP_JSON_T_ERROR;
	}
	<STR_P1>ESC              {
		s->str_esc++;
		PHP_JSON_CONDITION_GOTO_STR_P1();
	}
	<STR_P1>ESCPREF           {
		s->errcode = PHP_JSON_ERROR_SYNTAX;
		return PHP_JSON_T_ERROR;
	}
	<STR_P1>["]              {
		zend_string *str;
		size_t len;
string_end:
		len = (size_t)(s->cursor - s->str_start - s->str_esc - 1 + s->utf8_invalid_count);
		if (len == 0) {
			PHP_JSON_CONDITION_SET(JS);
			ZVAL_EMPTY_STRING(&s->value);
			return PHP_JSON_T_ESTRING;
		}
		str = zend_string_falloc(len, /* persistent */ false, /* fallible */ true);
		if (UNEXPECTED(!str)) {
			ZEND_ASSERT(ZEND_HAS_OOM());
			return PHP_JSON_T_ERROR;
		}
		ZSTR_VAL(str)[len] = '\0';
		ZVAL_STR(&s->value, str);
		if (UNEXPECTED(s->utf8_invalid)) {
			s->pstr = (php_json_ctype *) Z_STRVAL(s->value);
			s->cursor = s->str_start;
			PHP_JSON_CONDITION_SET_AND_GOTO(STR_P2_BIN);
		} else if (s->str_esc) {
			php_json_scanner_decode_string(s, (php_json_ctype *) Z_STRVAL(s->value));
			PHP_JSON_CONDITION_SET(JS);
			return PHP_JSON_T_STRING;
		} else {
			memcpy(Z_STRVAL(s->value), s->str_start, len);
			PHP_JSON_CONDITION_SET(JS);
			return PHP_JSON_T_STRING;
		}
	}
	<STR_P1>UTF8             { PHP_JSON_CONDITION_GOTO_STR_P1(); }
	<STR_P1>ANY              {
		if (s->options & (PHP_JSON_INVALID_UTF8_IGNORE | PHP_JSON_INVALID_UTF8_SUBSTITUTE)) {
			if (s->options & PHP_JSON_INVALID_UTF8_SUBSTITUTE) {
				if (s->utf8_invalid_count > INT_MAX - 2) {
					s->errcode = PHP_JSON_ERROR_UTF8;
					return PHP_JSON_T_ERROR;
				}
				s->utf8_invalid_count += 2;
			} else {
				s->utf8_invalid_count--;
			}
			s->utf8_invalid = 1;
			PHP_JSON_CONDITION_GOTO(STR_P1);
		}
		s->errcode = PHP_JSON_ERROR_UTF8;
		return PHP_JSON_T_ERROR;
	}
	<STR_P2_BIN>UTF16_1             {
		int utf16 = php_json_ucs2_to_int(s, 2);
		PHP_JSON_SCANNER_COPY_UTF();
		*(s->pstr++) = (unsigned char) utf16;
		s->str_start = s->cursor;
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}
	<STR_P2_BIN>UTF16_2             {
		int utf16 = php_json_ucs2_to_int(s, 3);
		PHP_JSON_SCANNER_COPY_UTF();
		*(s->pstr++) = (unsigned char) (0xc0 | (utf16 >> 6));
		*(s->pstr++) = (unsigned char) (0x80 | (utf16 & 0x3f));
		s->str_start = s->cursor;
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}
	<STR_P2_BIN>UTF16_3             {
		int utf16 = php_json_ucs2_to_int(s, 4);
		PHP_JSON_SCANNER_COPY_UTF();
		*(s->pstr++) = (unsigned char) (0xe0 | (utf16 >> 12));
		*(s->pstr++) = (unsigned char) (0x80 | ((utf16 >> 6) & 0x3f));
		*(s->pstr++) = (unsigned char) (0x80 | (utf16 & 0x3f));
		s->str_start = s->cursor;
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}
	<STR_P2_BIN>UTF16_4             {
		int utf32, utf16_hi, utf16_lo;
		utf16_hi = php_json_ucs2_to_int(s, 4);
		utf16_lo = php_json_ucs2_to_int_ex(s, 4, 7);
		utf32 = ((utf16_lo & 0x3FF) << 10) + (utf16_hi & 0x3FF) + 0x10000;
		PHP_JSON_SCANNER_COPY_UTF_SP();
		*(s->pstr++) = (unsigned char) (0xf0 | (utf32 >> 18));
		*(s->pstr++) = (unsigned char) (0x80 | ((utf32 >> 12) & 0x3f));
		*(s->pstr++) = (unsigned char) (0x80 | ((utf32 >> 6) & 0x3f));
		*(s->pstr++) = (unsigned char) (0x80 | (utf32 & 0x3f));
		s->str_start = s->cursor;
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}
	<STR_P2_BIN>ESCPREF          {
		unsigned char esc;
		PHP_JSON_SCANNER_COPY_ESC();
		switch (*s->cursor) {
			case 'b':
				esc = '\b';
				break;
			case 'f':
				esc = '\f';				break;
			case 'n':
				esc = '\n';
				break;
			case 'r':
				esc = '\r';
				break;
			case 't':
				esc = '\t';
				break;
			case '\\':
			case '/':
			case '"':
				esc = *s->cursor;
				break;
			default:
				s->errcode = PHP_JSON_ERROR_SYNTAX;
				return PHP_JSON_T_ERROR;
		}
		*(s->pstr++) = esc;
		++YYCURSOR;
		s->str_start = s->cursor;
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}
	<STR_P2_BIN>["] => JS        {
		PHP_JSON_SCANNER_COPY_ESC();
		return PHP_JSON_T_STRING;
	}
	<STR_P2_BIN>UTF8         { PHP_JSON_CONDITION_GOTO(STR_P2_BIN); }
	<STR_P2_BIN>ANY          {
		if (s->utf8_invalid) {
			PHP_JSON_SCANNER_COPY_ESC();
			if (s->options & PHP_JSON_INVALID_UTF8_SUBSTITUTE) {
				*(s->pstr++) = (unsigned char) (0xe0 | (0xfffd >> 12));
				*(s->pstr++) = (unsigned char) (0x80 | ((0xfffd >> 6) & 0x3f));
				*(s->pstr++) = (unsigned char) (0x80 | (0xfffd & 0x3f));
			}
			s->str_start = s->cursor;
		}
		PHP_JSON_CONDITION_GOTO(STR_P2_BIN);
	}

	<*>ANY                   {
		s->errcode = PHP_JSON_ERROR_SYNTAX;
		return PHP_JSON_T_ERROR;
	}
*/

}
