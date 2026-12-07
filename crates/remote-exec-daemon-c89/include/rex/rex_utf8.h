#ifndef REX_UTF8_H
#define REX_UTF8_H

#include "rex/rex_types.h"

/* Checks whether a byte span is strictly valid UTF-8. */
rex_bool rex_utf8_valid(const rex_u8 *data, rex_size len);

#endif
