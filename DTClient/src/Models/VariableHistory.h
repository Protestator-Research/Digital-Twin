//
// History of the values a digital twin published for its variables (recorded while the twin is open in the client).
//

#ifndef DIGITALTWIN_VARIABLEHISTORY_H
#define DIGITALTWIN_VARIABLEHISTORY_H

#include <deque>
#include <optional>

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>

#include <Model/State/StateTypes.h>

namespace DigitalTwin::Client {
    /**
     * One recorded value of a variable.
     */
    struct VariableSample {
        QDateTime Time;   // UTC, millisecond precision
        Model::VariableValue Value;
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
        qsizetype MaxSamples;
        QHash<QString, std::deque<VariableSample>> Samples;
    };
}

#endif //DIGITALTWIN_VARIABLEHISTORY_H
