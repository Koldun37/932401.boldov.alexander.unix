#include <cstdlib>
#include <iostream>
#include <pthread.h>
#include <string>
#include <unistd.h>

// Несериализуемое событие, передаваемое по указателю
class Event {
public:
    int id;
    std::string payload;

    Event(int eventId, const std::string& text)
        : id(eventId), payload(text) {}

    // Запрещаем копирование, чтобы объект передавался строго по указателю
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
};

class Monitor {
private:
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool ready;
    bool stopping;
    Event* data;

public:
    Monitor() : ready(false), stopping(false), data(nullptr) {
        pthread_mutex_init(&mutex, nullptr);
        pthread_cond_init(&cond, nullptr);
    }

    ~Monitor() {
        delete data;
        pthread_cond_destroy(&cond);
        pthread_mutex_destroy(&mutex);
    }

    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    // Вызывается потоком-поставщиком
    bool provide(Event* event) {
        pthread_mutex_lock(&mutex);

        // Если предыдущее событие ещё не обработано или идёт остановка
        if (ready || stopping) {
            pthread_mutex_unlock(&mutex);
            return false;
        }

        data = event;
        ready = true;

        // Вывод внутри критической секции гарантирует строгую очерёдность сообщений
        std::cout << "[Поставщик]   Отправлено событие #" << event->id
                  << " (\"" << event->payload << "\", ptr=" << event << ")"
                  << std::endl;

        pthread_cond_signal(&cond);
        pthread_mutex_unlock(&mutex);
        return true;
    }

    // Вызывается потоком-потребителем
    Event* consume() {
        pthread_mutex_lock(&mutex);

        // Цикл while защищает от ложных пробуждений (spurious wakeups)
        while (!ready && !stopping) {
            pthread_cond_wait(&cond, &mutex);
        }

        // Выходим, только если работа завершается и необработанных событий не осталось
        if (!ready && stopping) {
            pthread_mutex_unlock(&mutex);
            return nullptr;
        }

        Event* event = data;
        data = nullptr;
        ready = false;

        std::cout << "[Потребитель] Получено событие   #" << event->id
                  << " (\"" << event->payload << "\", ptr=" << event << ")"
                  << std::endl;

        pthread_mutex_unlock(&mutex);
        return event;
    }

    // Корректное завершение монитора
    void stop() {
        pthread_mutex_lock(&mutex);
        stopping = true;
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&mutex);
    }
};

struct ProducerArgs {
    Monitor* monitor;
    int totalEvents;
};

void* producerThread(void* arg) {
    ProducerArgs* args = static_cast<ProducerArgs*>(arg);

    for (int i = 1; i <= args->totalEvents; ++i) {
        sleep(1); // Задержка в 1 секунду

        Event* event = new Event(i, "Payload_" + std::to_string(i));

        // Если потребитель ещё не забрал предыдущее событие, ждём и пробуем снова
        while (!args->monitor->provide(event)) {
            usleep(10000);
        }
    }

    args->monitor->stop();
    return nullptr;
}

void* consumerThread(void* arg) {
    Monitor* monitor = static_cast<Monitor*>(arg);

    while (Event* event = monitor->consume()) {
        // Здесь может быть любая обработка объекта event
        delete event; // Освобождаем память после обработки
    }

    return nullptr;
}

int main(int argc, char* argv[]) {
    int totalEvents = 10; // По умолчанию 10 событий (можно передать число аргументом)
    if (argc == 2) {
        int parsed = std::atoi(argv[1]);
        if (parsed > 0) {
            totalEvents = parsed;
        }
    }

    Monitor monitor;
    ProducerArgs prodArgs{&monitor, totalEvents};

    pthread_t consumer;
    pthread_t producer;

    if (pthread_create(&consumer, nullptr, consumerThread, &monitor) != 0) {
        std::cerr << "Ошибка создания потока-потребителя\n";
        return 1;
    }

    if (pthread_create(&producer, nullptr, producerThread, &prodArgs) != 0) {
        std::cerr << "Ошибка создания потока-поставщика\n";
        monitor.stop();
        pthread_join(consumer, nullptr);
        return 1;
    }

    pthread_join(producer, nullptr);
    pthread_join(consumer, nullptr);

    return 0;
}
