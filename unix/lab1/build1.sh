#!/bin/sh

# Коды возврата:
# 1 - неверные аргументы
# 2 - исходный файл не найден или недоступен для чтения
# 3 - в файле не найден комментарий с Output:
# 4 - неподдерживаемый тип файла
# 5 - ошибка создания временного каталога
# 6 - ошибка компиляции / сборки
# 7 - ошибка копирования итогового файла

if [ "$#" -ne 1 ]; then
    echo "Использование: $0 <исходный_файл>" >&2
    exit 1
fi

SRC_FILE="$1"

if [ ! -f "$SRC_FILE" ] || [ ! -r "$SRC_FILE" ]; then
    echo "Ошибка: файл '$SRC_FILE' не найден или недоступен для чтения." >&2
    exit 2
fi

OUTPUT_NAME=$(sed -n '/Output:/{
    s/.*Output:[[:space:]]*//
    s/[[:space:]]*\*\/.*//
    s/[[:space:]]*$//
    p
    q
}' "$SRC_FILE")

if [ -z "$OUTPUT_NAME" ]; then
    echo "Ошибка: в файле '$SRC_FILE' не найдена директива 'Output:'." >&2
    exit 3
fi

TMP_DIR=""

cleanup() {
    rc=$?
    trap - EXIT HUP INT QUIT PIPE TERM
    if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
        rm -rf "$TMP_DIR"
    fi
    exit "$rc"
}

trap cleanup EXIT HUP INT QUIT PIPE TERM

TMP_DIR=$(mktemp -d) || {
    echo "Ошибка: не удалось создать временный каталог." >&2
    exit 5
}

SRC_DIR=$(dirname "$SRC_FILE")
SRC_BASE=$(basename "$SRC_FILE")

cp "$SRC_FILE" "$TMP_DIR/$SRC_BASE" || exit 5

case "$SRC_BASE" in
    *.c)
        if ! gcc -Wall -Wextra -O2 -o "$TMP_DIR/$OUTPUT_NAME" "$TMP_DIR/$SRC_BASE"; then
            echo "Ошибка компиляции C-файла." >&2
            exit 6
        fi
        BUILT_FILE="$TMP_DIR/$OUTPUT_NAME"
        ;;
    *.cpp|*.cc|*.cxx)
        if ! g++ -Wall -Wextra -O2 -o "$TMP_DIR/$OUTPUT_NAME" "$TMP_DIR/$SRC_BASE"; then
            echo "Ошибка компиляции C++-файла." >&2
            exit 6
        fi
        BUILT_FILE="$TMP_DIR/$OUTPUT_NAME"
        ;;
    *.tex)
        if ! (cd "$TMP_DIR" && pdflatex -interaction=nonstopmode "$SRC_BASE" >/dev/null); then
            echo "Ошибка сборки TeX-документа." >&2
            exit 6
        fi
        TEX_PDF="${SRC_BASE%.tex}.pdf"
        BUILT_FILE="$TMP_DIR/$TEX_PDF"
        ;;
    *)
        echo "Ошибка: неподдерживаемый формат файла '$SRC_BASE'." >&2
        exit 4
        ;;
esac

if [ ! -f "$BUILT_FILE" ]; then
    echo "Ошибка: ожидаемый результат сборки не найден." >&2
    exit 6
fi

if ! cp "$BUILT_FILE" "$SRC_DIR/$OUTPUT_NAME"; then
    echo "Ошибка: не удалось скопировать '$OUTPUT_NAME' в '$SRC_DIR'." >&2
    exit 7
fi

echo "Сборка завершена: $SRC_DIR/$OUTPUT_NAME"
