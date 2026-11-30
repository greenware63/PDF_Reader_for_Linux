#pragma once

#include <QString>

namespace ui {

class SecondaryDocumentProbe {
public:
    enum class Status {
        Ok,
        NotFound,
        NotRegularFile,
        TooLarge,
        Encrypted,
        Invalid,
        WorkerError
    };

    struct Result {
        Status status{Status::WorkerError};
        int pageCount{0};
        QString errorMessage;
        bool workerStopped{false};
    };

    static Result probe(const QString& path);
};

} // namespace ui
