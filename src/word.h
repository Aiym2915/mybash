#ifndef WORD_H
#define WORD_H

#include <stddef.h>

/* Метаданные позволяют раскрывать поддерживаемые пары $? в нужных позициях. */
typedef struct {
    size_t *status_offsets; /* Смещения раскрываемых пар $? в нормализованном слове. */
    size_t status_count;    /* Число сохранённых смещений. */
    size_t status_capacity; /* Вместимость динамического массива смещений. */
    int quoted;             /* Были ли исходные части слова заключены в кавычки. */
} WordMetadata;

/* Освобождает массив смещений и обнуляет метаданные. */
void word_metadata_free(WordMetadata *metadata);
/* Добавляет позицию раскрытия $? с автоматическим увеличением массива. */
int word_metadata_add_status(WordMetadata *metadata, size_t offset);
/* Создаёт независимую копию метаданных слова. */
int word_metadata_copy(WordMetadata *destination,
                       const WordMetadata *source);
/* Заменяет отмеченные пары $? десятичным представлением кода завершения. */
char *word_expand_status(const char *word, const WordMetadata *metadata,
                         int status);

#endif
