# Практическая работа №2 «Конкурентный контейнер»

Docker-образ и скрипт на **POSIX Shell** (`/bin/sh`) для конкурентного создания и удаления файлов несколькими контейнерами в одном разделяемом томе Docker без состояния гонки (*race condition*).

## Файлы
* `Dockerfile` — описание образа на базе `alpine:3.21` с точкой входа `worker.sh`;
* `worker.sh` — POSIX-совместимый скрипт конкурентного управления файлами;
* `README.md` — описание и инструкции по запуску.

## Как это работает
* При старте контейнер один раз генерирует уникальный идентификатор (UUID из `/proc/sys/kernel/random/uuid`, с резервным вариантом через `/dev/urandom`).
* В бесконечном цикле с паузой 1 секунда чередуются две операции: создание файла в общем томе `/data` и его последующее удаление.
* Поиск первого свободного имени (`001`, `002`, `003`, ...) и запись строки `<UUID> <порядковый_номер>` выполняются атомарно под эксклюзивной блокировкой `flock -x` на служебном файле `/data/.sync.lock`.
* Критическая секция минимальна по времени: логирование, `sleep 1` и удаление файла вынесены за пределы блокировки.
* Обработчик `trap` корректно перехватывает сигналы завершения (`HUP`, `INT`, `QUIT`, `PIPE`, `TERM`) и удаляет текущий созданный файл перед выходом контейнера.

## Сборка и запуск

Создание разделяемого тома и сборка образа:

```sh
docker volume create lab2-shared
docker build -t unix-lab2:1.0 .
```

### Запуск 1 контейнера

```sh
docker run -d --name lab2-single \
  --mount type=volume,src=lab2-shared,dst=/data \
  unix-lab2:1.0

docker logs -f lab2-single
docker stop lab2-single && docker rm lab2-single
```

### Запуск 10 или 50 контейнеров

Для 50 экземпляров замените `10` на `50` в команде `seq`:

```sh
for n in $(seq 1 10); do
    docker run -d --name "lab2-worker-$n" \
      --mount type=volume,src=lab2-shared,dst=/data \
      unix-lab2:1.0
done
```

Проверка содержимого общего тома во время работы:

```sh
docker run --rm --mount type=volume,src=lab2-shared,dst=/data alpine:3.21 \
  sh -c 'ls -la /data && head -n 1 /data/[0-9]* 2>/dev/null | head -n 30'
```

Штатная остановка и удаление всех запущенных контейнеров:

```sh
docker ps -q --filter "name=lab2-worker-" | xargs -r docker stop
docker ps -aq --filter "name=lab2-worker-" | xargs -r docker rm
```
