//
// History of the values a digital twin published for its variables (recorded while the twin is open in the client).
//

#ifndef DIGITALTWIN_VARIABLEHISTORY_H
#define DIGITALTWIN_VARIABLEHISTORY_H

#include <deque>
#include <optional>
#include <vector>

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>

#include <Model/State/StateTypes.h>

namespace DigitalTwin::Client {
    /**
     * A named parameter of a recorded function call.
     */
    struct CallParameter {
        QString Name;
        Model::VariableValue Value;
    };

    /**
     * One recorded value of a variable, or one recorded call of a function (path <variablePath>/<functionName>).
     */
    struct VariableSample {
        QDateTime Time;   // UTC, millisecond precision
        Model::VariableValue Value;   // not set for a call
        /** Per path: starts at 1, +1 per accepted sample; keeps counting when old samples are dropped. */
        qint64 Seq = 0;
        /** True for a function call: the parameters are in `Parameters`, `Value` is empty. */
        bool IsCall = false;
        std::vector<CallParameter> Parameters;
    };

    /**
     * The recorded samples of all variables of one twin, per path of the variable (relative to the twin). Every
     * variable keeps its newest samples only; when the limit is reached the oldest sample is dropped.
     *
     * Not thread safe: use it from the thread it lives in (the GUI thread).
     */
    class VariableHistory : public QObject {
        Q_OBJECT
    public:
        static constexpr qsizetype DefaultMaxSamples = 10000;

        explicit VariableHistory(qsizetype maxSamplesPerVariable = DefaultMaxSamples, QObject* parent = nullptr);
        ~VariableHistory() override = default;

        /**
         * Appends one sample per change of the result. The time of the samples is the time point of the result, or
         * the current time if the payload had none.
         */
        void append(const Model::UpdateResult& result);

        [[nodiscard]] qsizetype maxSamplesPerVariable() const;
        [[nodiscard]] qsizetype sampleCount(const QString& path) const;
        /** The samples of a variable, oldest first. Empty for a variable without samples. */
        [[nodiscard]] const std::deque<VariableSample>& samples(const QString& path) const;
        /** Seq of the newest sample of the path (= number of samples accepted so far); 0 without samples. */
        [[nodiscard]] qint64 lastSeq(const QString& path) const;
        /** True if the path is the path of a function (calls were recorded for it). */
        [[nodiscard]] bool isCallPath(const QString& path) const;
        /** All paths that have samples (variables and functions), unordered. */
        [[nodiscard]] QList<QString> paths() const;

        /**
         * Parses the JSON payload of a function call ({"time_point": ..., "parameters": [{"name": ..., <value fields>}]},
         * see DTClientUI/core/src/payload.rs) into its parameters. Nothing for a payload that is not a valid call.
         * Value shapes: boolean, integer, real, "n/d" (Rational), other text (String), real_value / imaginary_value
         * (Complex).
         */
        static std::optional<std::vector<CallParameter>> parseCallPayload(const std::string& payload);

        /**
         * The value as a number for a diagram. Real and Integer (a big Integer is stored as text), Boolean (0 or 1)
         * and Rational ("n/d"). Nothing for String, Complex, a Rational with denominator 0 and malformed or
         * non finite values.
         */
        static std::optional<double> numericValue(const Model::VariableValue& value);
        /** The value as text for a table. */
        static QString displayText(const Model::VariableValue& value);

    signals:
        /**
         * The oldest sample of the variable is removed (the limit is reached). Sent before and after the removal;
         * a following append is announced by sampleAboutToBeAdded / sampleAdded.
         */
        void oldestSampleAboutToBeDropped(const QString& path);
        void oldestSampleDropped(const QString& path);
        /** A sample is appended at the end of the samples of the variable. Sent before and after. */
        void sampleAboutToBeAdded(const QString& path);
        void sampleAdded(const QString& path);

    private:
        void push(const QString& path, VariableSample sample);

        qsizetype MaxSamples;
        QHash<QString, std::deque<VariableSample>> Samples;
        QHash<QString, qint64> LastSeq;
        QSet<QString> CallPaths;
    };
}

#endif //DIGITALTWIN_VARIABLEHISTORY_H
