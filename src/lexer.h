#ifndef LEXER_H
#define LEXER_H

/* Объявляет лексические ошибки и интерфейс преобразования текста в токены. */

#include "token.h"

typedef enum {
    /* Лексический разбор прошёл успешно. */
    LEXER_OK,
    /* Не закрыты одинарные кавычки. */
    LEXER_UNCLOSED_SINGLE_QUOTE,
    /* Не закрыты двойные кавычки. */
    LEXER_UNCLOSED_DOUBLE_QUOTE,
    /* Обратная косая черта не имеет следующего символа. */
    LEXER_UNEXPECTED_ESCAPE,
    /* Ввод содержит неподдерживаемую конструкцию оболочки. */
    LEXER_UNSUPPORTED_CONSTRUCT,
    /* У перенаправления указан неподдерживаемый номер дескриптора. */
    LEXER_UNSUPPORTED_FD,
    /* Не удалось выделить память для токенов. */
    LEXER_MEMORY_ERROR
} LexerError;

/* Разбирает строку и возвращает динамический массив токенов. */
Token *lexer_tokenize(const char *input, int *count, LexerError *error);

/* Возвращает понятное сообщение для кода ошибки лексера. */
const char *lexer_error_message(LexerError error);

#endif
