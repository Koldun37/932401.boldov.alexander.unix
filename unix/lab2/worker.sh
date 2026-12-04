#!/bin/sh

DATA_DIR="${DATA_DIR:-/data}"
LOCK_FILE="$DATA_DIR/.sync.lock"

if ! command -v flock >/dev/null 2>&1; then
    echo "Ошибка: утилита 'flock' не найдена." >&2
    exit 1
fi

if [ ! -d "$DATA_DIR" ] || [ ! -w "$DATA_DIR" ]; then
    echo "Ошибка: каталог '$DATA_DIR' не существует или недоступен для записи." >&2
    exit 1
fi

# Генерируем уникальный случайный ID контейнера один раз при старте
if [ -r /proc/sys/kernel/random/uuid ]; then
    read -r CONTAINER_ID < /proc/sys/kernel/random/uuid
else
    CONTAINER_ID=$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
fi

if [ -z "$CONTAINER_ID" ]; then
    echo "Ошибка: не удалось сгенерировать идентификатор контейнера." >&2
    exit 2
fi

CURRENT_FILE=""
STOP=0

cleanup() {
    rc=$?
    trap - EXIT HUP INT QUIT PIPE TERM
    if [ -n "$CURRENT_FILE" ] && [ -f "$CURRENT_FILE" ]; then
        rm -f "$CURRENT_FILE"
    fi
    exit "$rc"
}

on_signal() {
    STOP=1
}

trap cleanup EXIT
trap on_signal HUP INT QUIT PIPE TERM

COUNTER=0

while [ "$STOP" -eq 0 ]; do
    COUNTER=$((COUNTER + 1))

    # Атомарная секция: захват flock -> поиск первого свободного имени -> создание и запись файла
    TARGET_FILE=$(
        {
            flock -x 9 || exit 1
            i=1
            while :; do
                name=$(printf '%03d' "$i")
                path="$DATA_DIR/$name"
                if [ ! -e "$path" ]; then
                    printf '%s %d\n' "$CONTAINER_ID" "$COUNTER" > "$path" || exit 1
                    printf '%s\n' "$path"
                    break
                fi
                i=$((i + 1))
            done
        } 9>>"$LOCK_FILE"
    )

    if [ -z "$TARGET_FILE" ]; then
        if [ "$STOP" -ne 0 ]; then
            break
        fi
        echo "Ошибка: не удалось создать файл под блокировкой flock." >&2
        exit 3
    fi

    CURRENT_FILE="$TARGET_FILE"
    echo "[$CONTAINER_ID] Создан файл $(basename "$CURRENT_FILE") (номер $COUNTER)"

    sleep 1

    rm -f "$CURRENT_FILE"
    echo "[$CONTAINER_ID] Удалён файл $(basename "$CURRENT_FILE") (номер $COUNTER)"
    CURRENT_FILE=""

    if [ "$STOP" -eq 0 ]; then
        sleep 1
    fi
done
