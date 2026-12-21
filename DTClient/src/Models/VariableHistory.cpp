//
// History of the values a digital twin published for its variables.
//

#include "VariableHistory.h"

#include <chrono>
#include <cstdint>
#include <cmath>
#include <limits>

#include <QJsonDocument>
#include <QJsonObject>
#include <QTimeZone>

#include <nlohmann/json.hpp>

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
            VariableSample sample;
            sample.Time = time;
            sample.Value = change.value;
            push(QString::fromStdString(change.path), std::move(sample));
        }
        // Calls of functions that were triggered by the changes. A payload that cannot be read is not recorded.
        for (const auto& call : result.functionCalls) {
            auto parameters = parseCallPayload(call.second);
            if (!parameters.has_value())
                continue;
            VariableSample sample;
            sample.Time = time;
            sample.IsCall = true;
            sample.Parameters = std::move(*parameters);
            push(QString::fromStdString(call.first), std::move(sample));
        }
    }

    void VariableHistory::push(const QString& path, VariableSample sample) {
        auto& samples = Samples[path];
        if (static_cast<qsizetype>(samples.size()) >= MaxSamples) {
            emit oldestSampleAboutToBeDropped(path);
            samples.pop_front();
            emit oldestSampleDropped(path);
        }
        sample.Seq = ++LastSeq[path];
        if (sample.IsCall)
            CallPaths.insert(path);
        emit sampleAboutToBeAdded(path);
        samples.push_back(std::move(sample));
        emit sampleAdded(path);
    }

    qint64 VariableHistory::lastSeq(const QString& path) const {
        return LastSeq.value(path, 0);
    }

    bool VariableHistory::isCallPath(const QString& path) const {
        return CallPaths.contains(path);
    }

    QList<QString> VariableHistory::paths() const {
        return Samples.keys();
    }

    std::optional<std::vector<CallParameter>> VariableHistory::parseCallPayload(const std::string& payload) {
        using json = nlohmann::json;
        const json document = json::parse(payload, nullptr, false);
        if (!document.is_object() || !document.contains("parameters") || !document["parameters"].is_array())
            return std::nullopt;
        std::vector<CallParameter> parameters;
        for (const auto& item : document["parameters"]) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string())
                return std::nullopt;
            CallParameter parameter;
            parameter.Name = QString::fromStdString(item["name"].get<std::string>());
            Model::VariableValue& value = parameter.Value;
            if (item.contains("real_value") || item.contains("imaginary_value")) {
                if (!item.contains("real_value") || !item.contains("imaginary_value") ||
                    !item["real_value"].is_number() || !item["imaginary_value"].is_number())
                    return std::nullopt;
                value.type = Model::ValueType::Complex;
                json complex;
                complex["imaginaryValue"] = item["imaginary_value"].get<double>();
                complex["realValue"] = item["real_value"].get<double>();
                value.json = complex.dump();
            } else if (item.contains("value")) {
                const auto& raw = item["value"];
                if (raw.is_boolean()) {
                    value.type = Model::ValueType::Boolean;
                    value.num = raw.get<bool>() ? 1.0 : 0.0;
                } else if (raw.is_string()) {
                    const std::string text = raw.get<std::string>();
                    const auto slash = text.find('/');
                    bool isFraction = false;
                    if (slash != std::string::npos) {
                        bool okNumerator = false;
                        bool okDenominator = false;
                        QString::fromStdString(text.substr(0, slash)).trimmed().toLongLong(&okNumerator);
                        const qlonglong denominator = QString::fromStdString(text.substr(slash + 1)).trimmed().toLongLong(&okDenominator);
                        isFraction = okNumerator && okDenominator && denominator != 0;
                    }
                    value.type = isFraction ? Model::ValueType::Rational : Model::ValueType::String;
                    value.text = text;
                } else if (raw.is_number_integer()) {
                    value.type = Model::ValueType::Integer;
                    const double approx = raw.is_number_unsigned() ? static_cast<double>(raw.get<std::uint64_t>())
                                                                   : static_cast<double>(raw.get<std::int64_t>());
                    if (std::fabs(approx) > 9007199254740992.0)
                        value.text = raw.dump();   // exact digits
                    else
                        value.num = approx;
                } else if (raw.is_number()) {
                    value.type = Model::ValueType::Real;
                    value.num = raw.get<double>();
                } else {
                    return std::nullopt;
                }
            } else {
                return std::nullopt;
            }
            parameters.push_back(std::move(parameter));
        }
        return parameters;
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
