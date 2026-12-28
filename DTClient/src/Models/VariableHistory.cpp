//
// History of the values a digital twin published for its variables.
//

#include "VariableHistory.h"

#include <chrono>
#include <cmath>
#include <limits>

#include <QJsonDocument>
#include <QJsonObject>
#include <QTimeZone>

namespace DigitalTwin::Client {
    namespace {
        std::optional<double> parseDouble(const std::string& text) {
            bool ok = false;
            const double value = QString::fromStdString(text).trimmed().toDouble(&ok);
            if (!ok || !std::isfinite(value))
                return std::nullopt;
            return value;
        }

        QString formatNumber(double value) {
            // Whole numbers without exponent and decimals, other numbers with the precision of a double.
            if (std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 1e15)
                return QString::number(static_cast<qlonglong>(value));
            return QString::number(value, 'g', 15);
        }
    }

    VariableHistory::VariableHistory(qsizetype maxSamplesPerVariable, QObject* parent) :
            QObject(parent),
            MaxSamples(maxSamplesPerVariable > 0 ? maxSamplesPerVariable : 1) {
    }

    void VariableHistory::append(const Model::UpdateResult& result) {
        QDateTime time;
        if (result.timePoint.has_value()) {
            const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(result.timePoint->time_since_epoch());
            time = QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(milliseconds.count()), QTimeZone::UTC);
        } else {
            time = QDateTime::currentDateTimeUtc();
        }

        for (const auto& change : result.changes) {
            const QString path = QString::fromStdString(change.path);
            auto& samples = Samples[path];
            if (static_cast<qsizetype>(samples.size()) >= MaxSamples) {
                emit oldestSampleAboutToBeDropped(path);
                samples.pop_front();
                emit oldestSampleDropped(path);
            }
            emit sampleAboutToBeAdded(path);
            samples.push_back(VariableSample{time, change.value});
            emit sampleAdded(path);
        }
    }

    qsizetype VariableHistory::maxSamplesPerVariable() const {
        return MaxSamples;
    }

    qsizetype VariableHistory::sampleCount(const QString& path) const {
        const auto found = Samples.constFind(path);
        return found == Samples.constEnd() ? 0 : static_cast<qsizetype>(found->size());
    }

    const std::deque<VariableSample>& VariableHistory::samples(const QString& path) const {
        static const std::deque<VariableSample> empty;
        const auto found = Samples.constFind(path);
        return found == Samples.constEnd() ? empty : *found;
    }

    std::optional<double> VariableHistory::numericValue(const Model::VariableValue& value) {
        using Model::ValueType;
        switch (value.type) {
        case ValueType::Real:
        case ValueType::Integer:
        case ValueType::Boolean:
            if (value.num.has_value())
                return std::isfinite(*value.num) ? value.num : std::nullopt;
            if (value.text.has_value() && value.type == ValueType::Integer)
                return parseDouble(*value.text);
            return std::nullopt;
        case ValueType::Rational: {
            if (!value.text.has_value())
                return std::nullopt;
            const QString text = QString::fromStdString(*value.text);
            const auto parts = text.split('/');
            if (parts.size() != 2)
                return std::nullopt;
            const auto numerator = parseDouble(parts[0].toStdString());
            const auto denominator = parseDouble(parts[1].toStdString());
            if (!numerator || !denominator || *denominator == 0.0)
                return std::nullopt;
            const double quotient = *numerator / *denominator;
            return std::isfinite(quotient) ? std::optional<double>(quotient) : std::nullopt;
        }
        case ValueType::Complex:
        case ValueType::String:
            break;
        }
        return std::nullopt;
    }

    QString VariableHistory::displayText(const Model::VariableValue& value) {
        using Model::ValueType;
        switch (value.type) {
        case ValueType::Boolean:
            if (value.num.has_value())
                return *value.num != 0.0 ? QStringLiteral("true") : QStringLiteral("false");
            break;
        case ValueType::Complex:
            if (value.json.has_value()) {
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(*value.json));
                if (document.isObject()) {
                    const auto object = document.object();
                    if (object.value("realValue").isDouble() && object.value("imaginaryValue").isDouble()) {
                        const double real = object.value("realValue").toDouble();
                        const double imaginary = object.value("imaginaryValue").toDouble();
                        const QString sign = std::signbit(imaginary) ? QStringLiteral(" - ") : QStringLiteral(" + ");
                        return formatNumber(real) + sign + formatNumber(std::fabs(imaginary)) + QStringLiteral("i");
                    }
                }
                return QString::fromStdString(*value.json);
            }
            break;
        case ValueType::Real:
        case ValueType::Integer:
        case ValueType::Rational:
        case ValueType::String:
            break;
        }
        if (value.num.has_value())
            return formatNumber(*value.num);
        if (value.text.has_value())
            return QString::fromStdString(*value.text);
        if (value.json.has_value())
            return QString::fromStdString(*value.json);
        return {};
    }
}
