/* Управляет метаданными слов и раскрывает отложенные выражения кода возврата. */
#include "word.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Освобождает позиции раскрытия и возвращает метаданные в нулевое состояние. */
void word_metadata_free(WordMetadata *metadata)
{
    if (metadata == NULL) return;
    free(metadata->status_offsets);
    memset(metadata, 0, sizeof(*metadata));
}

/* Записывает смещение очередной пары $? в динамический массив метаданных. */
int word_metadata_add_status(WordMetadata *metadata, size_t offset)
{
    /* Некорректный указатель — ошибка аргумента, а не пустой список смещений. */
    if (metadata == NULL) {
        errno = EINVAL;
        return -1;
    }
    /* При заполнении массива увеличиваем его, сохраняя уже записанные позиции. */
    if (metadata->status_count == metadata->status_capacity) {
        /* Первое выделение небольшое; затем вместимость растёт геометрически. */
        size_t capacity = metadata->status_capacity == 0
            ? 4 : metadata->status_capacity * 2;
        /* Проверяем переполнение до умножения размера на размер элемента. */
        if (capacity < metadata->status_capacity
            || capacity > SIZE_MAX / sizeof(*metadata->status_offsets)) {
            errno = EOVERFLOW;
            return -1;
        }
        size_t *offsets = realloc(metadata->status_offsets,
                                  capacity * sizeof(*offsets));
        /* При ошибке старый указатель остаётся у структуры и будет освобождён позже. */
        if (offsets == NULL) return -1;
        metadata->status_offsets = offsets;
        metadata->status_capacity = capacity;
    }
    /* Новая позиция указывает на начало пары $? в нормализованном слове. */
    metadata->status_offsets[metadata->status_count++] = offset;
    return 0;
}

/* Создаёт копию метаданных, не связывая время жизни двух массивов. */
int word_metadata_copy(WordMetadata *destination,
                       const WordMetadata *source)
{
    /* Не копируем при отсутствии любого из обязательных объектов. */
    if (destination == NULL || source == NULL) {
        errno = EINVAL;
        return -1;
    }
    /* Готовим копию отдельно, чтобы destination не потерял старые данные при ошибке. */
    WordMetadata copy = {0};
    /* Признак кавычек задаёт расширение here-document и копируется вместе со смещениями. */
    copy.quoted = source->quoted;
    if (source->status_count != 0) {
        /* Защищаем размер выделения от переполнения size_t. */
        if (source->status_count
            > SIZE_MAX / sizeof(*copy.status_offsets)) {
            errno = EOVERFLOW;
            return -1;
        }
        /* Выделяем отдельную память: источник и копия имеют независимый срок жизни. */
        copy.status_offsets = malloc(source->status_count
                                     * sizeof(*copy.status_offsets));
        if (copy.status_offsets == NULL) return -1;
        memcpy(copy.status_offsets, source->status_offsets,
               source->status_count * sizeof(*copy.status_offsets));
        copy.status_count = source->status_count;
        copy.status_capacity = source->status_count;
    }
    /* Только после успешного копирования заменяем прежнее содержимое назначения. */
    word_metadata_free(destination);
    *destination = copy;
    return 0;
}

/* Подставляет код завершения только в отмеченные лексером позиции слова. */
char *word_expand_status(const char *word, const WordMetadata *metadata,
                         int status)
{
    if (word == NULL || metadata == NULL) {
        errno = EINVAL;
        return NULL;
    }

    char status_text[32];
    int status_length = snprintf(status_text, sizeof(status_text), "%d", status);
    if (status_length < 0 || (size_t)status_length >= sizeof(status_text)) {
        errno = EOVERFLOW;
        return NULL;
    }

    /* Рассчитываем длину результата заранее, чтобы выделить его одним блоком. */
    size_t source_length = strlen(word);
    size_t output_length = source_length;
    if ((size_t)status_length < 2) {
        /* Одноразрядный статус короче исходной пары на один байт. */
        if (metadata->status_count > source_length / 2) {
            errno = EINVAL;
            return NULL;
        }
        output_length -= metadata->status_count;
    } else {
        /* Для более длинного числа учитываем прирост от каждой заменяемой пары. */
        size_t extra_per_pair = (size_t)status_length - 2;
        /* Проверяем сумму и произведение до вычисления итогового размера. */
        if (extra_per_pair != 0
            && metadata->status_count > (SIZE_MAX - source_length - 1)
                / extra_per_pair) {
            errno = EOVERFLOW;
            return NULL;
        }
        output_length += metadata->status_count * extra_per_pair;
    }
    char *expanded = malloc(output_length + 1);
    if (expanded == NULL) return NULL;

    size_t input = 0;
    size_t output = 0;
    size_t status_index = 0;
    /* Копируем обычные байты и заменяем только позиции, отмеченные лексером. */
    while (input < source_length) {
        if (status_index < metadata->status_count
            && metadata->status_offsets[status_index] == input) {
            /* Защита от повреждённых метаданных: по смещению обязана находиться пара $?. */
            if (input + 1 >= source_length || word[input] != '$'
                || word[input + 1] != '?') {
                free(expanded);
                errno = EINVAL;
                return NULL;
            }
            memcpy(expanded + output, status_text, (size_t)status_length);
            /* Сдвигаем вход на два исходных байта и выход на длину подставленного числа. */
            output += (size_t)status_length;
            input += 2;
            status_index++;
        } else {
            /* Смещение меньше текущей позиции означает нарушение порядка метаданных. */
            if (status_index < metadata->status_count
                && metadata->status_offsets[status_index] < input) {
                free(expanded);
                errno = EINVAL;
                return NULL;
            }
            expanded[output++] = word[input++];
        }
    }
    /* Все метки должны быть использованы; лишняя метка указывает на некорректные данные. */
    if (status_index != metadata->status_count) {
        free(expanded);
        errno = EINVAL;
        return NULL;
    }
    /* Возвращаем вызывающему коду новую строку; он отвечает за её освобождение. */
    expanded[output] = '\0';
    return expanded;
}
