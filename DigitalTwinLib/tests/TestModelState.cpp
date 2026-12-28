// Tests of the state of the model (value encoding, change notification, tree walk, change sets, snapshot and
// restore). They need no backend: a DigitalTwinModel cannot be built offline, so the parts that it is made of
// (walkModelTree, StateTracking) are tested on hand-built Package and Component objects.
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <thread>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include "BaseFuctions/StringExtention.hpp"
#include "BECommunicationService.h"
#include "DigitalTwinManager.h"
#include "MQTT/entities/FunctionRegistrationRequest.hpp"
#include "MQTT/entities/FunctionValueEntity.h"
#include "MQTT/entities/JsonEntities.h"
#include "MQTT/entities/values/RealValueEntity.h"
#include "Model/DigitalTwinModel.h"
#include "Model/Entities/Component.h"
#include "Model/Entities/ElementOwner.h"
#include "Model/Entities/Function.h"
#include "Model/Entities/Package.h"
#include "Model/Entities/Port.h"
#include "Model/Entities/Variables/BooleanVariable.h"
#include "Model/Entities/Variables/ComplexVariable.h"
#include "Model/Entities/Variables/IntegerVariable.h"
#include "Model/Entities/Variables/PositiveVariable.h"
#include "Model/Entities/Variables/RationalVariable.h"
#include "Model/Entities/Variables/RealVariable.h"
#include "Model/Entities/Variables/StringVariable.h"
#include "Model/ModelBlocks.h"
#include "Model/State/ModelTree.h"
#include "Model/State/StateTracking.h"
#include "Model/State/StateTypes.h"
#include "Model/State/UpdateResultFilter.h"
#include "Model/State/ValueCodec.h"
#include "entities/DigitalTwin.h"

#include <kerml/root/annotations/TextualRepresentation.h>
#include <sysmlv2/rest/entities/Commit.h>
#include <sysmlv2/rest/entities/Project.h>

using namespace DigitalTwin::Model;

namespace {
	// ---------------------------------------------------------------------------------------------------------
	// Value encoding
	// ---------------------------------------------------------------------------------------------------------

	TEST(ValueCodec, RealIsStoredInNum) {
		const auto value = ValueCodec::encodeReal(1.5);
		EXPECT_EQ(value.type, ValueType::Real);
		ASSERT_TRUE(value.num.has_value());
		EXPECT_DOUBLE_EQ(*value.num, 1.5);
		EXPECT_FALSE(value.text.has_value());
		EXPECT_FALSE(value.json.has_value());
		double decoded = 0;
		ASSERT_TRUE(ValueCodec::decodeReal(value, decoded));
		EXPECT_DOUBLE_EQ(decoded, 1.5);
	}

	TEST(ValueCodec, NonFiniteRealIsWrittenAsZero) {
		EXPECT_EQ(*ValueCodec::encodeReal(std::numeric_limits<double>::quiet_NaN()).num, 0.0);
		EXPECT_EQ(*ValueCodec::encodeReal(std::numeric_limits<double>::infinity()).num, 0.0);
		EXPECT_EQ(*ValueCodec::encodeReal(-std::numeric_limits<double>::infinity()).num, 0.0);
	}

	TEST(ValueCodec, SmallIntegerIsStoredInNum) {
		for (const int64_t number : {int64_t{0}, int64_t{-7}, int64_t{42}, ValueCodec::MAX_EXACT_INTEGER, -ValueCodec::MAX_EXACT_INTEGER}) {
			const auto value = ValueCodec::encodeInteger(number);
			EXPECT_EQ(value.type, ValueType::Integer);
			ASSERT_TRUE(value.num.has_value()) << number;
			EXPECT_FALSE(value.text.has_value()) << number;
			int64_t decoded = 1;
			ASSERT_TRUE(ValueCodec::decodeInteger(value, decoded));
			EXPECT_EQ(decoded, number);
		}
	}

	TEST(ValueCodec, LargeIntegerIsStoredAsExactDigits) {
		const int64_t beyond = ValueCodec::MAX_EXACT_INTEGER + 1;   // 2^53 + 1 is not a double
		const auto value = ValueCodec::encodeInteger(beyond);
		EXPECT_FALSE(value.num.has_value());
		ASSERT_TRUE(value.text.has_value());
		EXPECT_EQ(*value.text, "9007199254740993");
		int64_t decoded = 0;
		ASSERT_TRUE(ValueCodec::decodeInteger(value, decoded));
		EXPECT_EQ(decoded, beyond);

		const auto smallest = ValueCodec::encodeInteger(std::numeric_limits<int64_t>::min());
		ASSERT_TRUE(smallest.text.has_value());
		ASSERT_TRUE(ValueCodec::decodeInteger(smallest, decoded));
		EXPECT_EQ(decoded, std::numeric_limits<int64_t>::min());
	}

	TEST(ValueCodec, IntegerDecodeRejectsFractionsAndGarbage) {
		VariableValue value;
		value.type = ValueType::Integer;
		value.num = 1.5;
		int64_t decoded = 99;
		EXPECT_FALSE(ValueCodec::decodeInteger(value, decoded));
		value.num.reset();
		value.text = "12x";
		EXPECT_FALSE(ValueCodec::decodeInteger(value, decoded));
		value.text = "";
		EXPECT_FALSE(ValueCodec::decodeInteger(value, decoded));
		EXPECT_EQ(decoded, 99);
	}

	TEST(ValueCodec, BooleanIsZeroOrOne) {
		EXPECT_EQ(*ValueCodec::encodeBoolean(true).num, 1.0);
		EXPECT_EQ(*ValueCodec::encodeBoolean(false).num, 0.0);
		bool decoded = false;
		ASSERT_TRUE(ValueCodec::decodeBoolean(ValueCodec::encodeBoolean(true), decoded));
		EXPECT_TRUE(decoded);
	}

	TEST(ValueCodec, RationalIsStoredAsFractionText) {
		const auto value = ValueCodec::encodeRational(-3, 4);
		EXPECT_EQ(value.type, ValueType::Rational);
		ASSERT_TRUE(value.text.has_value());
		EXPECT_EQ(*value.text, "-3/4");
		int64_t numerator = 0;
		int64_t denominator = 0;
		ASSERT_TRUE(ValueCodec::decodeRational(value, numerator, denominator));
		EXPECT_EQ(numerator, -3);
		EXPECT_EQ(denominator, 4);

		VariableValue broken;
		broken.type = ValueType::Rational;
		for (const char* text : {"3", "3/0", "a/b", "/4", "3/"}) {
			broken.text = text;
			EXPECT_FALSE(ValueCodec::decodeRational(broken, numerator, denominator)) << text;
		}
	}

	TEST(ValueCodec, StringIsStoredInText) {
		const auto value = ValueCodec::encodeString("h\xC3\xA4llo \"quoted\"");
		EXPECT_EQ(value.type, ValueType::String);
		std::string decoded;
		ASSERT_TRUE(ValueCodec::decodeString(value, decoded));
		EXPECT_EQ(decoded, "h\xC3\xA4llo \"quoted\"");
		ASSERT_TRUE(ValueCodec::decodeString(ValueCodec::encodeString(""), decoded));
		EXPECT_EQ(decoded, "");
	}

	TEST(ValueCodec, ComplexIsStoredAsJson) {
		const auto value = ValueCodec::encodeComplex(1.0, -2.5);
		EXPECT_EQ(value.type, ValueType::Complex);
		ASSERT_TRUE(value.json.has_value());
		EXPECT_EQ(*value.json, R"({"imaginaryValue":-2.5,"realValue":1.0})");
		double real = 0;
		double imaginary = 0;
		ASSERT_TRUE(ValueCodec::decodeComplex(value, real, imaginary));
		EXPECT_DOUBLE_EQ(real, 1.0);
		EXPECT_DOUBLE_EQ(imaginary, -2.5);

		const auto nonFinite = ValueCodec::encodeComplex(std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity());
		ASSERT_TRUE(ValueCodec::decodeComplex(nonFinite, real, imaginary));
		EXPECT_EQ(real, 0.0);
		EXPECT_EQ(imaginary, 0.0);
	}

	TEST(ValueCodec, DecodeRejectsAnotherType) {
		double real = 0;
		int64_t integer = 0;
		bool boolean = false;
		std::string text;
		EXPECT_FALSE(ValueCodec::decodeReal(ValueCodec::encodeInteger(1), real));
		EXPECT_FALSE(ValueCodec::decodeInteger(ValueCodec::encodeReal(1.0), integer));
		EXPECT_FALSE(ValueCodec::decodeBoolean(ValueCodec::encodeReal(1.0), boolean));
		EXPECT_FALSE(ValueCodec::decodeString(ValueCodec::encodeRational(1, 2), text));
		EXPECT_FALSE(ValueCodec::decodeComplex(ValueCodec::encodeString("{}"), real, real));
	}

	// ---------------------------------------------------------------------------------------------------------
	// Variables: state value and change notification
	// ---------------------------------------------------------------------------------------------------------

	class RecordingObserver : public IVariableObserver {
	public:
		std::vector<std::string> Names;
		void variableChanged(IVariable& variable) override { Names.push_back(variable.getName()); }
	};

	TEST(VariableState, EveryClassRoundTripsItsStateValue) {
		RealVariable real("r", 2.5);
		IntegerVariable integer("i", 7);
		BooleanVariable boolean("b", true);
		RationalVariable rational("q", 3, 4);
		ComplexVariable complex("c", 1.0, 2.0);
		StringVariable string("s", "text");
		PositiveVariable positive("p", 9u);

		EXPECT_EQ(real.getValueType(), ValueType::Real);
		EXPECT_EQ(integer.getValueType(), ValueType::Integer);
		EXPECT_EQ(boolean.getValueType(), ValueType::Boolean);
		EXPECT_EQ(rational.getValueType(), ValueType::Rational);
		EXPECT_EQ(complex.getValueType(), ValueType::Complex);
		EXPECT_EQ(string.getValueType(), ValueType::String);
		EXPECT_EQ(positive.getValueType(), ValueType::Integer);

		RealVariable real2("r");
		IntegerVariable integer2("i");
		BooleanVariable boolean2("b");
		RationalVariable rational2("q");
		ComplexVariable complex2("c");
		StringVariable string2("s");
		PositiveVariable positive2("p");
		EXPECT_TRUE(real2.setStateValue(real.getStateValue()));
		EXPECT_TRUE(integer2.setStateValue(integer.getStateValue()));
		EXPECT_TRUE(boolean2.setStateValue(boolean.getStateValue()));
		EXPECT_TRUE(rational2.setStateValue(rational.getStateValue()));
		EXPECT_TRUE(complex2.setStateValue(complex.getStateValue()));
		EXPECT_TRUE(string2.setStateValue(string.getStateValue()));
		EXPECT_TRUE(positive2.setStateValue(positive.getStateValue()));

		EXPECT_DOUBLE_EQ(real2.getValue(), 2.5);
		EXPECT_EQ(integer2.getValue(), 7);
		EXPECT_TRUE(boolean2.getValue());
		EXPECT_EQ(rational2.getValue(), boost::rational<long>(3, 4));
		EXPECT_EQ(complex2.getValue(), std::complex<double>(1.0, 2.0));
		EXPECT_EQ(string2.getValue(), "text");
		EXPECT_EQ(positive2.getValue(), 9u);
	}

	TEST(VariableState, WrongTypeOrRangeIsRejectedAndLeavesTheValue) {
		RealVariable real("r", 1.0);
		EXPECT_FALSE(real.setStateValue(ValueCodec::encodeString("x")));
		EXPECT_DOUBLE_EQ(real.getValue(), 1.0);

		PositiveVariable positive("p", 5u);
		EXPECT_FALSE(positive.setStateValue(ValueCodec::encodeInteger(-1)));
		EXPECT_EQ(positive.getValue(), 5u);

		IntegerVariable integer("i", 3);
		EXPECT_FALSE(integer.setStateValue(ValueCodec::encodeBoolean(true)));
		EXPECT_EQ(integer.getValue(), 3);

		RationalVariable rational("q", 1, 2);
		VariableValue zeroDenominator;
		zeroDenominator.type = ValueType::Rational;
		zeroDenominator.text = "1/0";
		EXPECT_FALSE(rational.setStateValue(zeroDenominator));
		EXPECT_EQ(rational.getValue(), boost::rational<long>(1, 2));
	}

	TEST(VariableState, DefaultPositiveIsReadable) {
		PositiveVariable positive("p");
		EXPECT_EQ(positive.getValue(), 0u);
	}

	TEST(VariableObserver, SetValueNotifiesTheVariableThenTheLinkedOnes) {
		RealVariable a("a");
		RealVariable b("b");
		RealVariable c("c");
		a.addLinkToVariable(&b);
		a.addLinkToVariable(&c);
		RecordingObserver observer;
		a.setObserver(&observer);
		b.setObserver(&observer);
		c.setObserver(&observer);

		a.setValue(3.0);
		// The linked variables are changed through setValueWithoutPropagation, which reports as well.
		EXPECT_EQ(observer.Names, (std::vector<std::string>{"a", "b", "c"}));
		EXPECT_DOUBLE_EQ(b.getValue(), 3.0);
	}

	TEST(VariableObserver, EveryClassNotifies) {
		RecordingObserver observer;
		RealVariable real("r");
		IntegerVariable integer("i");
		BooleanVariable boolean("b");
		RationalVariable rational("q");
		ComplexVariable complex("c");
		StringVariable string("s");
		PositiveVariable positive("p");
		for (IVariable* variable : std::vector<IVariable*>{&real, &integer, &boolean, &rational, &complex, &string, &positive})
			variable->setObserver(&observer);

		real.setValue(1.0);
		integer.setValue(1);
		boolean.setValue(true);
		rational.setValue(boost::rational<long>(1, 2));
		rational.setValue(1L, 3L);
		complex.setValue(std::complex<double>(1.0, 1.0));
		complex.setValue(2.0, 2.0);
		string.setValue("x");
		positive.setValue(1u);
		EXPECT_EQ(observer.Names.size(), 9u);

		// The state setter reports as well (it sets without propagation).
		observer.Names.clear();
		real.setStateValue(ValueCodec::encodeReal(5.0));
		EXPECT_EQ(observer.Names, std::vector<std::string>{"r"});
	}

	TEST(VariableObserver, RemovedObserverIsNotCalledAndCopyHasNone) {
		ElementOwner owner;
		RecordingObserver observer;
		RealVariable a("a", 1.0);
		a.setObserver(&observer);
		std::unique_ptr<IVariable> copy(a.copy());
		EXPECT_EQ(copy->getObserver(), nullptr);
		a.setObserver(nullptr);
		a.setValue(2.0);
		EXPECT_TRUE(observer.Names.empty());
	}

	// ---------------------------------------------------------------------------------------------------------
	// Tree walk
	// ---------------------------------------------------------------------------------------------------------

	/**
	 * A model like the builder makes it, without a backend:
	 *   Pkg: measurable pm, controllable pc, attribute pa; component definition Def (measurable temp, controllable set,
	 *        attribute label); instances i1 and i2 of Def.
	 *   Root: measurable x, nested component Sub (measurable y, attribute note), port P (attribute pp).
	 * Everything belongs to Owner, like the elements of a DigitalTwinModel belong to its ElementOwner.
	 */
	struct Fixture {
		ElementOwner Owner;   // first: the members below are created by it
		Package Pkg{"Pkg"};
		Component* Root = Owner.create<Component>("Root");
		Component* Sub = Owner.create<Component>("Sub");
		Port* P = Owner.create<Port>("P");
		RealVariable* PM = Owner.create<RealVariable>("pm");
		IntegerVariable* PC = Owner.create<IntegerVariable>("pc");
		StringVariable* PA = Owner.create<StringVariable>("pa");
		RealVariable* X = Owner.create<RealVariable>("x");
		RealVariable* Y = Owner.create<RealVariable>("y");
		StringVariable* Note = Owner.create<StringVariable>("note");
		StringVariable* PP = Owner.create<StringVariable>("pp");

		std::map<std::string, Package*> Packages;
		std::map<std::string, Component*> Components;
		std::map<std::string, Port*> Ports;

		Fixture()
		{
			Pkg.appendMeasurable(PM);
			Pkg.appendControllable(PC);
			Pkg.appendAttribute(PA);
			auto* definition = Owner.create<Component>("Def");
			definition->appendMeasurable(Owner.create<RealVariable>("temp"));
			definition->appendControllable(Owner.create<IntegerVariable>("set"));
			definition->appendAttribute(Owner.create<StringVariable>("label"));
			Pkg.appendComponent(definition);
			Pkg.instantiateComponent("i1", "Def", Owner);
			Pkg.instantiateComponent("i2", "Def", Owner);

			Root->appendMeasurable(X);
			Sub->appendMeasurable(Y);
			Sub->appendAttribute(Note);
			Root->appendComponent(Sub);
			P->appendAttribute(PP);
			Root->appendPort(P);

			Packages["Pkg"] = &Pkg;
			Components["Root"] = Root;
		}

		std::vector<ModelTreeEntry> walk() const { return walkModelTree(Packages, Components, Ports); }
	};

	const ModelTreeEntry* find(const std::vector<ModelTreeEntry>& entries, const std::string& path)
	{
		for (const auto& entry : entries)
			if (entry.info.path == path)
				return &entry;
		return nullptr;
	}

	TEST(ModelTree, ListsEveryElementWithKindAndType) {
		Fixture f;
		const auto entries = f.walk();
		const auto expect = [&](const std::string& path, ElementKind kind, std::optional<ValueType> type) {
			const auto* entry = find(entries, path);
			ASSERT_NE(entry, nullptr) << path;
			EXPECT_EQ(entry->info.kind, kind) << path;
			EXPECT_EQ(entry->info.valueType, type) << path;
			EXPECT_EQ(entry->variable != nullptr, type.has_value()) << path;
		};
		expect("Pkg", ElementKind::Package, std::nullopt);
		expect("Pkg/pm", ElementKind::Measurable, ValueType::Real);
		expect("Pkg/pc", ElementKind::Controllable, ValueType::Integer);
		expect("Pkg/pa", ElementKind::Attribute, ValueType::String);
		expect("Pkg/i1", ElementKind::Component, std::nullopt);
		expect("Pkg/i1/temp", ElementKind::Measurable, ValueType::Real);
		expect("Pkg/i1/set", ElementKind::Controllable, ValueType::Integer);
		expect("Pkg/i1/label", ElementKind::Attribute, ValueType::String);
		expect("Pkg/i2/set", ElementKind::Controllable, ValueType::Integer);
		expect("Root", ElementKind::Component, std::nullopt);
		expect("Root/x", ElementKind::Measurable, ValueType::Real);
		expect("Root/Sub", ElementKind::Component, std::nullopt);
		expect("Root/Sub/y", ElementKind::Measurable, ValueType::Real);
		expect("Root/Sub/note", ElementKind::Attribute, ValueType::String);
		expect("Root/P", ElementKind::Port, std::nullopt);
		expect("Root/P/pp", ElementKind::Attribute, ValueType::String);
		// The definition is a template without state, only its instances are part of the tree.
		EXPECT_EQ(find(entries, "Pkg/Def"), nullptr);
		EXPECT_EQ(find(entries, "Pkg/Def/temp"), nullptr);
	}

	TEST(ModelTree, ParentsComeFirstAndPathsAreUnique) {
		Fixture f;
		const auto entries = f.walk();
		std::set<std::string> seen;
		for (const auto& entry : entries) {
			const auto& info = entry.info;
			EXPECT_TRUE(seen.insert(info.path).second) << "duplicate " << info.path;
			if (info.parentPath.empty()) {
				EXPECT_EQ(info.path, info.name);
			}
			else {
				EXPECT_TRUE(seen.count(info.parentPath)) << info.path << " precedes its parent " << info.parentPath;
				EXPECT_EQ(info.path, info.parentPath + "/" + info.name);
			}
		}
	}

	TEST(ModelTree, VariablePathsEqualTheMqttTopicPaths) {
		Fixture f;
		const auto entries = f.walk();
		const auto check = [&](const std::string& root, const std::vector<std::pair<std::string, IVariable*>>& mqtt) {
			ASSERT_FALSE(mqtt.empty());
			for (const auto& [topic, variable] : mqtt) {
				const auto* entry = find(entries, root + "/" + topic);
				ASSERT_NE(entry, nullptr) << root << "/" << topic;
				EXPECT_EQ(entry->variable, variable) << root << "/" << topic;
			}
		};
		check("Pkg", f.Pkg.getAllMQTTVariables());
		check("Root", f.Root->getAllMQTTVariables());
	}

	TEST(ModelTree, SharedMeasurableIsListedUnderEveryPath) {
		Fixture f;
		const auto entries = f.walk();
		const auto* first = find(entries, "Pkg/i1/temp");
		const auto* second = find(entries, "Pkg/i2/temp");
		ASSERT_NE(first, nullptr);
		ASSERT_NE(second, nullptr);
		EXPECT_EQ(first->variable, second->variable);
		// Controllables and attributes of the instances are own copies / the shared ones, but never the definition's.
		EXPECT_NE(find(entries, "Pkg/i1/set")->variable, find(entries, "Pkg/i2/set")->variable);
	}

	TEST(ModelTree, FirstElementWinsOnAPathCollision) {
		ElementOwner owner;
		Component root("C");
		auto* controllable = owner.create<IntegerVariable>("v");
		auto* measurable = owner.create<RealVariable>("v");
		root.appendControllable(controllable);
		root.appendMeasurable(measurable);
		std::map<std::string, Component*> components{{"C", &root}};
		const auto entries = walkModelTree({}, components, {});
		const auto* entry = find(entries, "C/v");
		ASSERT_NE(entry, nullptr);
		EXPECT_EQ(entry->variable, controllable);   // the precedence of resolveVariable
		EXPECT_EQ(std::count_if(entries.begin(), entries.end(), [](const auto& e) { return e.info.path == "C/v"; }), 1);
	}

	TEST(ModelTree, EmptyModelHasNoElements) {
		EXPECT_TRUE(walkModelTree({}, {}, {}).empty());
	}

	// ---------------------------------------------------------------------------------------------------------
	// Change sets, snapshot and restore
	// ---------------------------------------------------------------------------------------------------------

	TEST(StateTracking, ChangeSetHasTheAddressedVariableFirstThenTheDerivedOnes) {
		Fixture f;
		f.X->addLinkToVariable(f.Y);
		f.Y->addLinkToVariable(f.X);
		StateTracking tracking(f.walk());
		{
			StateTracking::Scope scope(tracking);
			f.Y->setValue(4.5);
			const auto changes = tracking.collectChanges(f.Y, "Root/Sub/y");
			ASSERT_EQ(changes.size(), 2u);
			EXPECT_EQ(changes[0].path, "Root/Sub/y");
			EXPECT_FALSE(changes[0].derived);
			EXPECT_EQ(changes[1].path, "Root/x");
			EXPECT_TRUE(changes[1].derived);
			EXPECT_DOUBLE_EQ(*changes[0].value.num, 4.5);
			EXPECT_DOUBLE_EQ(*changes[1].value.num, 4.5);
		}
	}

	TEST(StateTracking, SharedVariableIsReportedUnderEveryPath) {
		Fixture f;
		StateTracking tracking(f.walk());
		auto* shared = static_cast<RealVariable*>(find(tracking.entries(), "Pkg/i1/temp")->variable);
		StateTracking::Scope scope(tracking);
		shared->setValue(21.0);
		const auto changes = tracking.collectChanges(shared, "Pkg/i2/temp");
		ASSERT_EQ(changes.size(), 2u);
		EXPECT_EQ(changes[0].path, "Pkg/i2/temp");   // the path the client addressed
		EXPECT_FALSE(changes[0].derived);
		EXPECT_EQ(changes[1].path, "Pkg/i1/temp");
		EXPECT_TRUE(changes[1].derived);
	}

	TEST(StateTracking, UnknownAddressedPathFallsBackToTheFirstPath) {
		Fixture f;
		StateTracking tracking(f.walk());
		StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		const auto changes = tracking.collectChanges(f.X, "Root.x");   // an alias that resolveVariable accepts
		ASSERT_EQ(changes.size(), 1u);
		EXPECT_EQ(changes[0].path, "Root/x");
		EXPECT_FALSE(changes[0].derived);
	}

	TEST(StateTracking, ChangesOutsideAScopeAreNotRecorded) {
		Fixture f;
		StateTracking tracking(f.walk());
		f.X->setValue(1.0);
		{
			StateTracking::Scope scope(tracking);
		}
		EXPECT_TRUE(tracking.collectChanges(f.X, "Root/x").empty());
		f.X->setValue(2.0);
		EXPECT_TRUE(tracking.collectChanges(f.X, "Root/x").empty());
	}

	TEST(StateTracking, ScopeStartsEmptyAndVariablesOutsideTheTreeAreLeftOut) {
		Fixture f;
		RealVariable outside("outside");
		f.X->addLinkToVariable(&outside);
		StateTracking tracking(f.walk());
		StateTracking::Scope first(tracking);
		f.X->setValue(1.0);
		EXPECT_EQ(tracking.collectChanges(f.X, "Root/x").size(), 1u);   // `outside` has no path
		EXPECT_DOUBLE_EQ(outside.getValue(), 1.0);
	}

	TEST(StateTracking, VariableThatWasNotSetIsNotReported) {
		Fixture f;
		StateTracking tracking(f.walk());
		StateTracking::Scope scope(tracking);
		EXPECT_TRUE(tracking.collectChanges(f.X, "Root/x").empty());
	}

	TEST(StateTracking, DestructorRemovesTheObservers) {
		Fixture f;
		{
			StateTracking tracking(f.walk());
			EXPECT_NE(f.X->getObserver(), nullptr);
		}
		EXPECT_EQ(f.X->getObserver(), nullptr);
	}

	TEST(StateTracking, SnapshotListsEveryVariablePath) {
		Fixture f;
		f.X->setValue(1.25);
		f.Note->setValue("n");
		StateTracking tracking(f.walk());
		const auto state = tracking.snapshot();
		size_t variables = 0;
		for (const auto& entry : tracking.entries())
			if (entry.variable)
				++variables;
		EXPECT_EQ(state.size(), variables);
		const auto x = std::find_if(state.begin(), state.end(), [](const auto& s) { return s.path == "Root/x"; });
		ASSERT_NE(x, state.end());
		EXPECT_DOUBLE_EQ(*x->value.num, 1.25);
		const auto note = std::find_if(state.begin(), state.end(), [](const auto& s) { return s.path == "Root/Sub/note"; });
		ASSERT_NE(note, state.end());
		EXPECT_EQ(*note->value.text, "n");
	}

	TEST(StateTracking, RestoreSetsValuesWithoutPropagationAndSkipsMismatches) {
		Fixture f;
		f.X->addLinkToVariable(f.Y);
		f.Y->addLinkToVariable(f.X);
		StateTracking tracking(f.walk());

		const std::vector<VariableState> stored{
			{"Root/x", ValueCodec::encodeReal(9.0)},
			{"Root/Sub/note", ValueCodec::encodeString("restored")},
			{"Pkg/pc", ValueCodec::encodeInteger(11)},
			{"Pkg/pm", ValueCodec::encodeString("wrong type")},   // type mismatch
			{"Root/Sub/gone", ValueCodec::encodeReal(1.0)},       // unknown path
			{"Root", ValueCodec::encodeReal(1.0)},                // an element without value
		};
		EXPECT_EQ(tracking.restore(stored), 3u);
		EXPECT_DOUBLE_EQ(f.X->getValue(), 9.0);
		EXPECT_DOUBLE_EQ(f.Y->getValue(), 0.0);   // the linked variable was not touched
		EXPECT_EQ(f.Note->getValue(), "restored");
		EXPECT_EQ(static_cast<IntegerVariable*>(f.PC)->getValue(), 11);
		EXPECT_DOUBLE_EQ(f.PM->getValue(), 0.0);
	}

	TEST(StateTracking, SnapshotThenRestoreIsTheIdentity) {
		Fixture f;
		f.X->setValue(3.5);
		f.PC->setValue(8);
		f.PA->setValue("a");
		StateTracking tracking(f.walk());
		const auto saved = tracking.snapshot();
		f.X->setValue(0.0);
		f.PC->setValue(0);
		f.PA->setValue("");
		EXPECT_EQ(tracking.restore(saved), saved.size());
		EXPECT_DOUBLE_EQ(f.X->getValue(), 3.5);
		EXPECT_EQ(f.PC->getValue(), 8);
		EXPECT_EQ(f.PA->getValue(), "a");
	}

	// ---------------------------------------------------------------------------------------------------------
	// Function triggers
	// ---------------------------------------------------------------------------------------------------------

	/**
	 * Verify(x, y) with return variable Pkg/pm, built like the model builder does it: the arguments are the model
	 * variables Root/x and Root/Sub/y themselves.
	 */
	struct FunctionFixture : Fixture {
		Function* Verify = Owner.create<Function>("Verify");

		FunctionFixture()
		{
			Verify->appendParameterName("a");
			Verify->appendParameterName("b");
			Verify->appendParameter(X);
			Verify->appendParameter(Y);
			Verify->setReturnVariable(PM);
			PM->setFunctionInvocation(Verify);
		}
	};

	TEST(FunctionTrigger, AllChangedArgumentsTriggerTheFunctionOnce) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		{
			const StateTracking::Scope scope(tracking);
			f.X->setValue(4.5);
			f.Y->setValue(1.5);
			f.X->setValue(5.5);   // a further change does not record the function again
			f.Y->setValue(2.5);
			const auto triggered = tracking.collectTriggeredFunctions();
			ASSERT_EQ(triggered.size(), 1u);
			EXPECT_EQ(triggered[0].function, f.Verify);
			EXPECT_EQ(triggered[0].returnVariablePaths, std::vector<std::string>{"Pkg/pm"});
			// The payload is built from the parameters of the function, they carry the new value.
			const auto arguments = triggered[0].function->getParameters();
			ASSERT_EQ(arguments.size(), 2u);
			EXPECT_DOUBLE_EQ(static_cast<RealVariable*>(arguments[0])->getValue(), 5.5);
		}
	}

	TEST(FunctionTrigger, UnrelatedChangeTriggersNothing) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.PC->setValue(3);
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
	}

	TEST(FunctionTrigger, ChangeThroughLinkedVariableTriggers) {
		ElementOwner owner;
		// Shape of registerFunction: the function takes new variables that are linked to the model variable.
		FunctionFixture f;
		auto* registered = owner.create<Function>("Registered");
		auto* argument = owner.create<RealVariable>("arg");
		f.X->addLinkToVariable(argument);
		registered->appendParameterName("arg");
		registered->appendParameter(argument);
		registered->setReturnVariable(f.Y);
		f.Y->setFunctionInvocation(registered);

		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(2.0);   // propagates to the argument, which is not part of the tree
		{
			// Registered has the single argument that received the value; Verify still waits for y.
			const auto first = tracking.collectTriggeredFunctions();
			ASSERT_EQ(first.size(), 1u);
			EXPECT_EQ(first[0].function, registered);
		}
		f.Y->setValue(1.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 2u);
		std::set<Function*> functions{triggered[0].function, triggered[1].function};
		EXPECT_TRUE(functions.count(registered));
		EXPECT_TRUE(functions.count(f.Verify));
		EXPECT_DOUBLE_EQ(argument->getValue(), 2.0);
		for (const auto& entry : triggered)
			if (entry.function == registered)
				EXPECT_EQ(entry.returnVariablePaths, std::vector<std::string>{"Root/Sub/y"});
	}

	TEST(FunctionTrigger, FunctionOfTwoChangedArgumentsIsRecordedOnce) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(2.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 1u);
		EXPECT_EQ(triggered[0].function, f.Verify);
	}

	TEST(FunctionTrigger, RestoreAndChangesOutsideAScopeTriggerNothing) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		f.X->setValue(1.0);   // no scope
		f.Y->setValue(1.0);
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
		tracking.restore({{"Root/x", ValueCodec::encodeReal(9.0)}, {"Root/Sub/y", ValueCodec::encodeReal(9.0)}});
		EXPECT_DOUBLE_EQ(f.X->getValue(), 9.0);
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
	}

	TEST(FunctionTrigger, ChangesOutsideAScopeDoNotCountAsDelivery) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		f.X->setValue(1.0);   // outside a scope: no delivery
		tracking.restore({{"Root/x", ValueCodec::encodeReal(2.0)}});
		const StateTracking::Scope scope(tracking);
		f.Y->setValue(1.0);   // x has delivered nothing that counts
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
		f.X->setValue(3.0);
		EXPECT_EQ(tracking.collectTriggeredFunctions().size(), 1u);
	}

	TEST(FunctionTrigger, OneArgumentAloneDoesNotFire) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
	}

	TEST(FunctionTrigger, CompletionAcrossTwoScopesFiresInTheSecondOnly) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		{
			const StateTracking::Scope scope(tracking);
			f.X->setValue(1.0);
			EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
		}
		{
			const StateTracking::Scope scope(tracking);
			f.Y->setValue(1.0);
			const auto triggered = tracking.collectTriggeredFunctions();
			ASSERT_EQ(triggered.size(), 1u);
			EXPECT_EQ(triggered[0].function, f.Verify);
		}
	}

	TEST(FunctionTrigger, AfterFiringAllArgumentsMustDeliverAgain) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		{
			const StateTracking::Scope scope(tracking);
			f.X->setValue(1.0);
			f.Y->setValue(1.0);
			EXPECT_EQ(tracking.collectTriggeredFunctions().size(), 1u);
		}
		{
			const StateTracking::Scope scope(tracking);
			f.X->setValue(2.0);
			EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
			f.X->setValue(3.0);
			EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
		}
		{
			const StateTracking::Scope scope(tracking);
			f.Y->setValue(2.0);   // y completes the second round
			EXPECT_EQ(tracking.collectTriggeredFunctions().size(), 1u);
		}
	}

	TEST(FunctionTrigger, RepeatedDeliveryOfOneArgumentDoesNotComplete) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		for (int round = 0; round < 3; ++round) {
			const StateTracking::Scope scope(tracking);
			f.X->setValue(10.0 + round);
			EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
		}
	}

	TEST(FunctionTrigger, FunctionWithAnUnresolvedArgumentNeverFires) {
		ElementOwner owner;
		FunctionFixture f;
		auto* unresolved = owner.create<Function>("Unresolved");
		unresolved->appendParameter(f.X);
		unresolved->appendParameter(nullptr);
		unresolved->setReturnVariable(f.PC);
		f.PC->setFunctionInvocation(unresolved);
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.X->setValue(2.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		for (const auto& entry : triggered)
			EXPECT_NE(entry.function, unresolved);
	}

	TEST(FunctionTrigger, FunctionWithoutArgumentsNeverFires) {
		ElementOwner owner;
		FunctionFixture f;
		auto* none = owner.create<Function>("None");
		none->setReturnVariable(f.PC);
		f.PC->setFunctionInvocation(none);
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(1.0);
		for (const auto& entry : tracking.collectTriggeredFunctions())
			EXPECT_NE(entry.function, none);
	}

	TEST(FunctionTrigger, SameVariableForTwoParametersFiresOnOneChange) {
		ElementOwner owner;
		FunctionFixture f;
		auto* twice = owner.create<Function>("Twice");
		twice->appendParameter(f.X);
		twice->appendParameter(f.X);
		twice->setReturnVariable(f.PC);
		f.PC->setFunctionInvocation(twice);
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 1u);   // Verify still waits for y
		EXPECT_EQ(triggered[0].function, twice);
	}

	TEST(FunctionTrigger, ReturnVariableOfOneFunctionCanBeTheArgumentOfAnother) {
		ElementOwner owner;
		FunctionFixture f;
		auto* next = owner.create<Function>("Next");
		next->appendParameterName("v");
		next->appendParameter(f.PM);   // the return variable of Verify
		next->setReturnVariable(f.PC);
		f.PC->setFunctionInvocation(next);
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(1.0);
		{
			const auto triggered = tracking.collectTriggeredFunctions();
			ASSERT_EQ(triggered.size(), 1u);
			EXPECT_EQ(triggered[0].function, f.Verify);
		}
		f.PM->setValue(5.0);   // the result of Verify arrives (like an update of <pm>/return)
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 2u);
		EXPECT_EQ(triggered[1].function, next);
		EXPECT_EQ(triggered[1].returnVariablePaths, std::vector<std::string>{"Pkg/pc"});
	}

	TEST(FunctionTrigger, NewScopeForgetsTheLastTriggers) {
		FunctionFixture f;
		StateTracking tracking(f.walk());
		{
			const StateTracking::Scope scope(tracking);
			f.X->setValue(1.0);
			f.Y->setValue(1.0);
			EXPECT_EQ(tracking.collectTriggeredFunctions().size(), 1u);
		}
		const StateTracking::Scope scope(tracking);
		EXPECT_TRUE(tracking.collectTriggeredFunctions().empty());
	}

	TEST(FunctionTrigger, ReturnVariableOutsideTheTreeIsSkipped) {
		ElementOwner owner;
		FunctionFixture f;
		auto* outside = owner.create<RealVariable>("outside");   // not part of the tree
		auto* foreign = owner.create<Function>("Foreign");
		foreign->appendParameter(f.X);
		foreign->setReturnVariable(outside);
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(1.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 1u);   // Foreign returns a variable that is not in the tree
		EXPECT_EQ(triggered[0].function, f.Verify);
	}

	TEST(FunctionTrigger, ArgumentsRegisterOnceAndNullIsIgnored) {
		RealVariable x("x");
		Function function("F");
		function.appendParameter(&x);
		function.appendParameter(&x);
		function.appendParameter(nullptr);
		x.addTriggeredFunction(nullptr);
		EXPECT_EQ(x.getTriggeredFunctions().size(), 1u);
		function.trigger(x);   // no return variable: nothing happens
	}

	TEST(FunctionTrigger, RebindRegistersTheCopyAtItsArguments) {
		RealVariable x("x");
		RealVariable copyOfX("x");
		RealVariable result("result");
		Function function("F");
		function.appendParameterName("a");
		function.appendParameter(&x);
		std::unique_ptr<Function> copy(function.rebind({{&x, &copyOfX}}, &result));
		EXPECT_EQ(copyOfX.getTriggeredFunctions(), std::vector<Function*>{copy.get()});
		EXPECT_EQ(x.getTriggeredFunctions(), std::vector<Function*>{&function});
	}

	TEST(FunctionTrigger, ReplacedInvocationNoLongerFires) {
		ElementOwner owner;
		FunctionFixture f;
		auto* replacement = owner.create<Function>("Verify");
		replacement->appendParameterName("a");
		replacement->appendParameter(f.X);
		replacement->setReturnVariable(f.PM);
		f.PM->setFunctionInvocation(replacement);   // like registerFunction on the same return variable

		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(1.0);   // the old function is complete now, and is consumed
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 1u);   // the old function still has X as argument, but is not the invocation any more
		EXPECT_EQ(triggered[0].function, replacement);
	}

	TEST(FunctionTrigger, InstantiatedComponentsReportTheirOwnCopies) {
		ElementOwner owner;
		// F(temp) -> set on a definition; temp is shared by all instances, set is copied with a rebound function.
		auto* root = owner.create<Component>("Root");
		auto* definition = owner.create<Component>("Def");
		auto* temp = owner.create<RealVariable>("temp");
		auto* set = owner.create<IntegerVariable>("set");
		definition->appendMeasurable(temp);
		definition->appendControllable(set);
		auto* function = owner.create<Function>("F");
		function->appendParameterName("t");
		function->appendParameter(temp);
		function->setReturnVariable(set);
		set->setFunctionInvocation(function);
		root->appendComponent(definition->instantiate("i1", owner));
		root->appendComponent(definition->instantiate("i2", owner));

		StateTracking tracking({walkModelTree({}, {{"Root", root}}, {})});
		const StateTracking::Scope scope(tracking);
		temp->setValue(7.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		std::set<std::string> paths;
		for (const auto& entry : triggered) {
			EXPECT_NE(entry.function, function);   // the definition's own invocation is not part of the tree
			for (const auto& path : entry.returnVariablePaths)
				paths.insert(path);
		}
		EXPECT_EQ(triggered.size(), 2u);
		EXPECT_EQ(paths, (std::set<std::string>{"Root/i1/set", "Root/i2/set"}));
	}

	namespace {
		/// Updates the variable and returns the return variable paths of every function that fired because of it.
		std::set<std::string> firedPaths(StateTracking& tracking, IVariable* variable, double value) {
			const StateTracking::Scope scope(tracking);
			static_cast<RealVariable*>(variable)->setValue(value);
			std::set<std::string> paths;
			for (const auto& entry : tracking.collectTriggeredFunctions())
				for (const auto& path : entry.returnVariablePaths)
					paths.insert(path);
			return paths;
		}

		Function* invocationOf(Function* function, std::vector<IVariable*> arguments, IVariable* returnVariable) {
			for (const auto argument : arguments) {
				function->appendParameterName("p");
				function->appendParameter(argument);
			}
			function->setReturnVariable(returnVariable);
			returnVariable->setFunctionInvocation(function);
			return function;
		}
	}

	TEST(FunctionTrigger, InstantiatedMeasurableWithFunctionIsACopyBoundToTheInstance) {
		ElementOwner owner;
		auto* root = owner.create<Component>("Root");
		auto* definition = owner.create<Component>("Def");
		auto* a = owner.create<RealVariable>("a");
		auto* shared = owner.create<RealVariable>("shared");   // measurable without function
		auto* s = owner.create<RealVariable>("s");             // measurable with function
		definition->appendControllable(a);
		definition->appendMeasurable(shared);
		definition->appendMeasurable(s);
		auto* function = invocationOf(owner.create<Function>("F"), {a}, s);
		auto* i1 = definition->instantiate("i1", owner);
		auto* i2 = definition->instantiate("i2", owner);
		root->appendComponent(i1);
		root->appendComponent(i2);

		EXPECT_EQ(i1->getMeasurable("shared"), shared);
		EXPECT_EQ(i2->getMeasurable("shared"), shared);
		EXPECT_NE(i1->getMeasurable("s"), s);
		EXPECT_NE(i1->getMeasurable("s"), i2->getMeasurable("s"));
		EXPECT_EQ(definition->getMeasurable("s"), s);
		EXPECT_EQ(s->getFunctionInvovation(), function);   // the definition keeps its own invocation
		const auto* inv1 = i1->getMeasurable("s")->getFunctionInvovation();
		const auto* inv2 = i2->getMeasurable("s")->getFunctionInvovation();
		ASSERT_NE(inv1, nullptr);
		ASSERT_NE(inv2, nullptr);
		EXPECT_NE(inv1, inv2);
		EXPECT_NE(inv1, function);
		EXPECT_EQ(inv1->getReturnVariable(), i1->getMeasurable("s"));
		EXPECT_EQ(inv1->getParameters(), std::vector<IVariable*>{i1->getControllable("a")});
		EXPECT_EQ(inv2->getParameters(), std::vector<IVariable*>{i2->getControllable("a")});
		EXPECT_EQ(function->getParameters(), std::vector<IVariable*>{a});

		StateTracking tracking({walkModelTree({}, {{"Root", root}}, {})});
		EXPECT_EQ(firedPaths(tracking, i1->getControllable("a"), 1.0), std::set<std::string>{"Root/i1/s"});
		EXPECT_EQ(firedPaths(tracking, i2->getControllable("a"), 2.0), std::set<std::string>{"Root/i2/s"});
		EXPECT_TRUE(firedPaths(tracking, a, 3.0).empty());   // the definition's variable is not part of the tree
	}

	TEST(FunctionTrigger, InstantiateRebindsArgumentsDeclaredAfterTheFunctionAndFunctionCarryingMeasurables) {
		ElementOwner owner;
		// Variables are visited by name: the controllable "c" has an argument "z" that comes later, and an
		// argument "m" that is a measurable with a function itself. "x" is a measurable argument that stays shared.
		auto* root = owner.create<Component>("Root");
		auto* definition = owner.create<Component>("Def");
		auto* c = owner.create<RealVariable>("c");
		auto* z = owner.create<RealVariable>("z");
		auto* x = owner.create<RealVariable>("x");
		auto* m = owner.create<RealVariable>("m");
		definition->appendControllable(c);
		definition->appendControllable(z);
		definition->appendMeasurable(m);
		definition->appendMeasurable(x);
		invocationOf(owner.create<Function>("G"), {z}, m);
		invocationOf(owner.create<Function>("H"), {z, m, x}, c);
		auto* i1 = definition->instantiate("i1", owner);
		auto* i2 = definition->instantiate("i2", owner);
		root->appendComponent(i1);
		root->appendComponent(i2);

		const std::vector<IVariable*> expected{i1->getControllable("z"), i1->getMeasurable("m"), x};
		EXPECT_EQ(i1->getControllable("c")->getFunctionInvovation()->getParameters(), expected);
		EXPECT_EQ(i1->getMeasurable("m")->getFunctionInvovation()->getParameters(),
		          std::vector<IVariable*>{i1->getControllable("z")});

		StateTracking tracking({walkModelTree({}, {{"Root", root}}, {})});
		// z delivers to G (-> m) and to H (-> c), but H waits for m and x as well.
		EXPECT_EQ(firedPaths(tracking, i1->getControllable("z"), 1.0), std::set<std::string>{"Root/i1/m"});
		// The shared x delivers to H of both instances; i2 has delivered nothing else.
		EXPECT_TRUE(firedPaths(tracking, x, 1.0).empty());
		// m of i1 delivers to H of i1 only, which is now complete.
		EXPECT_EQ(firedPaths(tracking, i1->getMeasurable("m"), 2.0), std::set<std::string>{"Root/i1/c"});
		// H of i2 still waits for z and m.
		EXPECT_TRUE(firedPaths(tracking, i2->getMeasurable("m"), 2.0).empty());
	}

	TEST(FunctionTrigger, InstantiateRebindsArgumentsInNestedParts) {
		ElementOwner owner;
		auto* root = owner.create<Component>("Root");
		auto* inner = owner.create<Component>("Inner");
		auto* in = owner.create<RealVariable>("in");
		inner->appendControllable(in);
		auto* outer = owner.create<Component>("Outer");
		outer->appendComponent(inner);
		auto* out = owner.create<RealVariable>("out");
		outer->appendMeasurable(out);
		invocationOf(owner.create<Function>("N"), {in}, out);   // an argument that lives in a nested part
		auto* instance = outer->instantiate("o", owner);
		root->appendComponent(instance);

		const auto* invocation = instance->getMeasurable("out")->getFunctionInvovation();
		ASSERT_NE(invocation, nullptr);
		EXPECT_EQ(invocation->getParameters(), std::vector<IVariable*>{instance->getComponent("Inner")->getControllable("in")});
		StateTracking tracking({walkModelTree({}, {{"Root", root}}, {})});
		EXPECT_EQ(firedPaths(tracking, instance->getComponent("Inner")->getControllable("in"), 1.0),
		          std::set<std::string>{"Root/o/out"});
	}

	TEST(FunctionTrigger, AttributesAndPortVariablesGetNoFunctionTopic) {
		ElementOwner owner;
		FunctionFixture f;
		for (IVariable* returnVariable : std::vector<IVariable*>{f.Note, f.PP, f.PA}) {
			auto* function = owner.create<Function>("G");
			function->appendParameterName("a");
			function->appendParameter(f.X);
			function->setReturnVariable(returnVariable);
			returnVariable->setFunctionInvocation(function);
		}
		StateTracking tracking(f.walk());
		const StateTracking::Scope scope(tracking);
		f.X->setValue(1.0);
		f.Y->setValue(1.0);
		const auto triggered = tracking.collectTriggeredFunctions();
		ASSERT_EQ(triggered.size(), 1u);   // only Verify, whose return variable is a measurable
		EXPECT_EQ(triggered[0].function, f.Verify);
	}

	TEST(FunctionValueEntity, CarriesTheGivenTimePoint) {
		using namespace DigitalTwin::Communication;
		const auto early = std::chrono::system_clock::now() - std::chrono::hours(5);
		const auto late = early + std::chrono::hours(2);
		const auto make = [](std::chrono::system_clock::time_point timePoint) {
			return FunctionValueEntity({{"a", std::make_shared<RealValueEntity>(1.5)}}, timePoint);
		};
		auto first = make(early);
		auto second = make(late);
		EXPECT_EQ(first.getTimepoint(), early);
		EXPECT_EQ(second.getTimepoint(), late);
		EXPECT_NE(first.getJson(), second.getJson());
		EXPECT_EQ(first.getJson(), make(early).getJson());
	}

	TEST(UpdateResultFilter, KeepsFunctionCallsAndTimePoint) {
		UpdateResult result;
		result.timePoint = std::chrono::system_clock::now();
		result.changes.push_back(VariableChange{"A", ValueCodec::encodeReal(1.0), false});
		result.functionCalls.emplace_back("A/F", "{}");
		const auto filtered = dropAliasChanges(result, "A", [](const std::string&) -> const void* { return nullptr; });
		EXPECT_EQ(filtered.functionCalls, result.functionCalls);
		const auto resolved = dropAliasChanges(result, "A", [&result](const std::string&) -> const void* { return &result; });
		EXPECT_EQ(resolved.functionCalls, result.functionCalls);
		EXPECT_EQ(resolved.timePoint, result.timePoint);
	}

	// ---------------------------------------------------------------------------------------------------------
	// Function join through a real DigitalTwinModel
	// ---------------------------------------------------------------------------------------------------------

	/**
	 * Answers every GET with the elements of one document commit as JSON, on a loopback port. It stands in for the
	 * SysML v2 server that DigitalTwinModel::buildDigitalTwinModel downloads the model code from (through the
	 * DigitalTwinManager and the CommunicationService, which are not virtual); nothing else of the server is needed.
	 */
	class StubModelServer {
	public:
		explicit StubModelServer(const std::string& modelCode)
			: Acceptor(Context, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0))
		{
			const auto commit = createDocumentCommit("Doc", {std::make_shared<KerML::Entities::TextualRepresentation>("SysMLv2", modelCode)});
			nlohmann::json elements = nlohmann::json::array();
			for (const auto& element : commit.Elements)
				elements.push_back(nlohmann::json::parse(element->serializeToJson()));
			Body = elements.dump();
			Worker = std::thread([this] { serve(); });
		}

		~StubModelServer()
		{
			Stopping = true;
			boost::system::error_code ignored;
			boost::asio::io_context wake;
			boost::asio::ip::tcp::socket socket(wake);
			socket.connect(Acceptor.local_endpoint(), ignored);   // unblocks accept()
			Worker.join();
		}

		std::string url() const { return "http://127.0.0.1:" + std::to_string(Acceptor.local_endpoint().port()); }

	private:
		void serve()
		{
			while (!Stopping) {
				boost::asio::ip::tcp::socket socket(Context);
				boost::system::error_code error;
				Acceptor.accept(socket, error);
				if (error || Stopping)
					continue;
				boost::asio::streambuf request;
				boost::asio::read_until(socket, request, "\r\n\r\n", error);
				const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
				                             std::to_string(Body.size()) + "\r\nConnection: close\r\n\r\n" + Body;
				boost::asio::write(socket, boost::asio::buffer(response), error);
				socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, error);
			}
		}

		boost::asio::io_context Context;
		boost::asio::ip::tcp::acceptor Acceptor;
		std::string Body;
		std::atomic<bool> Stopping{false};
		std::thread Worker;
	};

	/// A fixed time point (seconds after a base far in the past), so that it can be told from the current time.
	std::chrono::system_clock::time_point timePointOf(int second)
	{
		return std::chrono::system_clock::time_point(std::chrono::seconds(1700000000 + second));
	}

	/**
	 * A model with a part Machine (instance m) in the package Plant. It holds two functions that the model builder
	 * creates from invocation expressions, Mix(a, b) -> r with two arguments and Twice(x) -> y with one (their
	 * return variables are controllables or measurables: those are copied per instance together with an own
	 * function invocation), and the variables u, v (controllable) and w (measurable) that registerFunction links a function to.
	 * The topics of the variables of the instance are Plant/m/<name>.
	 */
	const char* const JOIN_MODEL_CODE = R"(package Plant {
	private import ScalarValues::*;
	metadata def Measurable;
	metadata def Controllable;
	calc def Mix { in a : Real; in b : Real; return : Real; }
	calc def Twice { in x : Real; return : Real; }
	part def Machine {
		attribute a : Real { @Controllable; }
		attribute b : Real { @Controllable; }
		attribute r : Real = Mix(a, b) { @Controllable; }
		attribute s : Real = Mix(a, b) { @Measurable; }
		attribute x : Real { @Controllable; }
		attribute y : Real = Twice(x) { @Controllable; }
		attribute u : Real { @Controllable; }
		attribute v : Real { @Controllable; }
		attribute w : Real { @Measurable; }
	}
	part m : Machine;
})";

	/// libcurl sends requests to 127.0.0.1 through http_proxy / ALL_PROXY unless no_proxy lists it, and the stub
	/// server is not reachable through a proxy. Appends the loopback addresses to no_proxy, once per process.
	bool bypassProxyForLoopback()
	{
		static const bool done = [] {
			for (const char* name : {"no_proxy", "NO_PROXY"})
			{
				const char* current = std::getenv(name);
				std::string value = current ? current : "";
				if (!value.empty())
					value += ",";
				value += "127.0.0.1,localhost";
#ifdef _WIN32
				_putenv_s(name, value.c_str());
#else
				setenv(name, value.c_str(), 1);
#endif
			}
			return true;
		}();
		return done;
	}

	/// A DigitalTwinModel built through the real code path (manager, communication service, model builder) from
	/// JOIN_MODEL_CODE; only the HTTP server behind the communication service is the stub.
	struct JoinModel {
		bool LoopbackWithoutProxy = bypassProxyForLoopback();   // first member: before the first request
		StubModelServer Server{JOIN_MODEL_CODE};
		DigitalTwin::Backend::Communication::CommunicationService Service{Server.url(), ""};
		DigitalTwin::DigitalTwinManager Manager{&Service, nullptr, false};
		std::shared_ptr<SysMLv2::REST::Project> Project = std::make_shared<SysMLv2::REST::Project>("Plant", "", "main");
		std::shared_ptr<SysMLv2::REST::Commit> Commit = std::make_shared<SysMLv2::REST::Commit>("test", Project);
		std::shared_ptr<SysMLv2::REST::DigitalTwin> Twin = std::make_shared<SysMLv2::REST::DigitalTwin>("Twin", Project, Commit);
		DigitalTwinModel Model{Twin, &Manager};

		/// Registers Blend(p = Plant/m/u, q = Plant/m/v) with the return variable Plant/m/w, like a computing client does.
		void registerBlend()
		{
			DigitalTwin::Communication::FunctionRegistrationRequest request(
				"Plant::Blend", {{"p", "Plant::m::u"}, {"q", "Plant::m::v"}}, "Plant::m::w");
			const auto delta = Model.registerFunction(&request);
			ASSERT_EQ(delta.size(), 2u);   // the function topic and the return topic
		}
	};

	/// The JSON payload of a real variable; the time point is a fixed one, so that it differs from "now".
	std::string realPayload(double value, int second)
	{
		nlohmann::json json;
		json[DigitalTwin::Communication::JsonEntities::VALUE_ENTITY] = value;
		json[DigitalTwin::Communication::JsonEntities::TIME_POINT_ENTITY] =
			CPSBASELIB::STD_EXTENTION::StringExtention::timepointToString(timePointOf(second));
		return json.dump();
	}

	/// The value of the parameter `name` of a function payload.
	double parameterOf(const std::string& functionPayload, const std::string& name)
	{
		const auto json = nlohmann::json::parse(functionPayload);
		for (const auto& parameter : json["parameters"])
			if (parameter["name"] == name)
				return parameter[DigitalTwin::Communication::JsonEntities::VALUE_ENTITY].get<double>();
		ADD_FAILURE() << "no parameter " << name << " in " << functionPayload;
		return 0.0;
	}

	std::string timePointOfPayload(const std::string& functionPayload)
	{
		return nlohmann::json::parse(functionPayload)[DigitalTwin::Communication::JsonEntities::TIME_POINT_ENTITY].get<std::string>();
	}

	/// A function with two arguments in JoinModel, built by the model builder or registered with registerFunction.
	struct JoinCase {
		std::string Name;
		bool Registered;
		std::string FirstPath, SecondPath;           // the two arguments in the model
		std::string FirstParameter, SecondParameter; // their names in the function payload
		std::string Topic;                           // <return variable>/<function name>
	};

	void PrintTo(const JoinCase& joinCase, std::ostream* out) { *out << joinCase.Name; }

	class FunctionJoinEndToEnd : public ::testing::TestWithParam<JoinCase> {
	protected:
		void SetUp() override
		{
			if (GetParam().Registered)
				ASSERT_NO_FATAL_FAILURE(Join.registerBlend());
		}

		std::string timePointString(int second) const
		{
			return CPSBASELIB::STD_EXTENTION::StringExtention::timepointToString(timePointOf(second));
		}

		/// The result of the update with the calls of the function under test only. Other functions of the model
		/// that share its arguments (Mix -> s) must not decide whether these tests pass.
		UpdateResult update(const std::string& path, double value, int second)
		{
			auto result = Join.Model.updateVariable(path, realPayload(value, second));
			const auto& topic = GetParam().Topic;
			result.functionCalls.erase(std::remove_if(result.functionCalls.begin(), result.functionCalls.end(),
				[&topic](const auto& call) { return call.first != topic; }), result.functionCalls.end());
			return result;
		}

		UpdateResult updateFirst(double value, int second) { return update(GetParam().FirstPath, value, second); }
		UpdateResult updateSecond(double value, int second) { return update(GetParam().SecondPath, value, second); }

		JoinModel Join;
	};

	TEST_P(FunctionJoinEndToEnd, FirstArgumentAloneDoesNotFire) {
		const auto result = updateFirst(1.5, 1);
		EXPECT_FALSE(result.changes.empty());   // the update itself was applied
		EXPECT_TRUE(result.functionCalls.empty());
	}

	TEST_P(FunctionJoinEndToEnd, SecondArgumentInALaterUpdateFiresOnceWithBothValues) {
		ASSERT_TRUE(updateFirst(1.5, 1).functionCalls.empty());
		const auto result = updateSecond(2.5, 2);
		ASSERT_EQ(result.functionCalls.size(), 1u);
		EXPECT_EQ(result.functionCalls[0].first, GetParam().Topic);
		const auto& payload = result.functionCalls[0].second;
		EXPECT_DOUBLE_EQ(parameterOf(payload, GetParam().FirstParameter), 1.5);
		EXPECT_DOUBLE_EQ(parameterOf(payload, GetParam().SecondParameter), 2.5);
		// The time point is the one of the payload that completed the join, not the one of the first delivery.
		EXPECT_EQ(timePointOfPayload(payload), timePointString(2));
		EXPECT_NE(timePointOfPayload(payload), timePointString(1));
	}

	TEST_P(FunctionJoinEndToEnd, AfterFiringAllArgumentsMustDeliverAgain) {
		ASSERT_TRUE(updateFirst(1.0, 1).functionCalls.empty());
		ASSERT_EQ(updateSecond(2.0, 2).functionCalls.size(), 1u);

		// The state was reset: the first argument alone does not fire, neither does it a second time.
		EXPECT_TRUE(updateFirst(3.0, 3).functionCalls.empty());
		EXPECT_TRUE(updateFirst(4.0, 4).functionCalls.empty());
		const auto result = updateSecond(5.0, 5);
		ASSERT_EQ(result.functionCalls.size(), 1u);
		EXPECT_EQ(result.functionCalls[0].first, GetParam().Topic);
		EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, GetParam().FirstParameter), 4.0);
		EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, GetParam().SecondParameter), 5.0);
		EXPECT_EQ(timePointOfPayload(result.functionCalls[0].second), timePointString(5));

		// And the other way round: the second argument alone does not fire after a firing.
		EXPECT_TRUE(updateSecond(6.0, 6).functionCalls.empty());
		const auto third = updateFirst(7.0, 7);
		ASSERT_EQ(third.functionCalls.size(), 1u);
		EXPECT_DOUBLE_EQ(parameterOf(third.functionCalls[0].second, GetParam().FirstParameter), 7.0);
		EXPECT_DOUBLE_EQ(parameterOf(third.functionCalls[0].second, GetParam().SecondParameter), 6.0);
	}

	TEST_P(FunctionJoinEndToEnd, SameArgumentTwiceDoesNotFire) {
		EXPECT_TRUE(updateFirst(1.0, 1).functionCalls.empty());
		EXPECT_TRUE(updateFirst(1.0, 2).functionCalls.empty());   // not even with an unchanged value
		EXPECT_TRUE(updateFirst(2.0, 3).functionCalls.empty());
		// The function is still waiting for the other argument.
		EXPECT_EQ(updateSecond(1.0, 4).functionCalls.size(), 1u);
	}

	// Note for the two restore tests: in the Registered case a restore never reaches the arguments of the function
	// (they are linked copies and restoring does not propagate), so only the ModelBuilt case can catch a restore
	// that counts as a delivery. The Registered case shows that the restore leaves the pending state alone.
	TEST_P(FunctionJoinEndToEnd, RestoreStateDoesNotCountAsDelivery) {
		// Restore the stored value of the second argument only, before anything was delivered.
		VariableState stored{GetParam().SecondPath, ValueCodec::encodeReal(9.0)};
		EXPECT_EQ(Join.Model.restoreState({stored}), 1u);
		EXPECT_DOUBLE_EQ(static_cast<RealVariable*>(Join.Model.getVariableWithAddress(GetParam().SecondPath))->getValue(), 9.0);

		// The restored value is no delivery: the first argument alone does not complete the join.
		EXPECT_TRUE(updateFirst(1.0, 1).functionCalls.empty());
		// A real delivery of the second one does, and the payload carries it instead of the restored value.
		const auto result = updateSecond(3.0, 2);
		ASSERT_EQ(result.functionCalls.size(), 1u);
		EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, GetParam().FirstParameter), 1.0);
		EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, GetParam().SecondParameter), 3.0);
	}

	TEST_P(FunctionJoinEndToEnd, RestoreStateKeepsAPendingDelivery) {
		ASSERT_TRUE(updateFirst(1.0, 1).functionCalls.empty());
		// Restore the complete state of the model, including the first argument.
		auto state = Join.Model.snapshotState();
		for (auto& entry : state)
			if (entry.path == GetParam().FirstPath)
				entry.value = ValueCodec::encodeReal(8.0);
		EXPECT_GE(Join.Model.restoreState(state), 1u);

		// The delivery of the first argument from before the restore is still pending, the second one completes the join.
		const auto result = updateSecond(2.0, 2);
		ASSERT_EQ(result.functionCalls.size(), 1u);
		EXPECT_EQ(result.functionCalls[0].first, GetParam().Topic);
		EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, GetParam().SecondParameter), 2.0);
	}

	INSTANTIATE_TEST_SUITE_P(Functions, FunctionJoinEndToEnd, ::testing::Values(
		JoinCase{"ModelBuilt", false, "Plant/m/a", "Plant/m/b", "a", "b", "Plant/m/r/Mix"},
		JoinCase{"Registered", true, "Plant/m/u", "Plant/m/v", "p", "q", "Plant/m/w/Blend"}),
		[](const ::testing::TestParamInfo<JoinCase>& info) { return info.param.Name; });

	TEST(FunctionJoinEndToEndSingleArgument, FiresOnEveryUpdateOfTheArgument) {
		JoinModel join;
		for (int i = 1; i <= 3; ++i) {
			// The last value is the same as the one before: a delivery counts, whether the value changed or not.
			const double value = (i == 3) ? 2.0 : static_cast<double>(i);
			const auto result = join.Model.updateVariable("Plant/m/x", realPayload(value, i));
			ASSERT_EQ(result.functionCalls.size(), 1u) << "update " << i;
			EXPECT_EQ(result.functionCalls[0].first, "Plant/m/y/Twice");
			EXPECT_DOUBLE_EQ(parameterOf(result.functionCalls[0].second, "x"), value);
			EXPECT_EQ(timePointOfPayload(result.functionCalls[0].second),
			          CPSBASELIB::STD_EXTENTION::StringExtention::timepointToString(timePointOf(i)));
		}
	}

	TEST(FunctionJoinEndToEndSingleArgument, OtherFunctionsDoNotFire) {
		ElementOwner owner;
		// The updates of the arguments of Mix are no deliveries for Twice and vice versa.
		JoinModel join;
		EXPECT_TRUE(join.Model.updateVariable("Plant/m/a", realPayload(1.0, 1)).functionCalls.empty());
		const auto twice = join.Model.updateVariable("Plant/m/x", realPayload(1.0, 2));
		ASSERT_EQ(twice.functionCalls.size(), 1u);
		EXPECT_EQ(twice.functionCalls[0].first, "Plant/m/y/Twice");
		EXPECT_TRUE(join.Model.updateVariable("Plant/m/a", realPayload(2.0, 3)).functionCalls.empty());
	}

	/**
	 * Component::instantiate copies a measurable that has a function invocation and rebinds the invocation to the
	 * variables of the instance, so Mix(a, b) -> s fires for Plant/m/a and Plant/m/b like Mix(a, b) -> r.
	 */
	TEST(FunctionJoinEndToEndInstance, MeasurableReturnFiresForTheArgumentsOfTheInstance) {
		JoinModel join;
		EXPECT_TRUE(join.Model.updateVariable("Plant/m/a", realPayload(1.0, 1)).functionCalls.empty());
		const auto result = join.Model.updateVariable("Plant/m/b", realPayload(2.0, 2));
		ASSERT_EQ(result.functionCalls.size(), 2u);   // Mix -> r and Mix -> s
		std::set<std::string> topics;
		for (const auto& call : result.functionCalls)
		{
			topics.insert(call.first);
			EXPECT_DOUBLE_EQ(parameterOf(call.second, "a"), 1.0);
			EXPECT_DOUBLE_EQ(parameterOf(call.second, "b"), 2.0);
		}
		EXPECT_EQ(topics, (std::set<std::string>{"Plant/m/r/Mix", "Plant/m/s/Mix"}));
	}

	TEST(FunctionJoinEndToEndRegistration, SeedValuesAreNoDelivery) {
		JoinModel join;
		// Delivered before the registration: the new argument is seeded with it (setStateValue) but it is no delivery.
		ASSERT_TRUE(join.Model.updateVariable("Plant/m/u", realPayload(4.0, 1)).functionCalls.empty());
		ASSERT_NO_FATAL_FAILURE(join.registerBlend());
		const auto second = join.Model.updateVariable("Plant/m/v", realPayload(5.0, 2));
		EXPECT_TRUE(second.functionCalls.empty());
		const auto first = join.Model.updateVariable("Plant/m/u", realPayload(6.0, 3));
		ASSERT_EQ(first.functionCalls.size(), 1u);
		EXPECT_DOUBLE_EQ(parameterOf(first.functionCalls[0].second, "p"), 6.0);
		EXPECT_DOUBLE_EQ(parameterOf(first.functionCalls[0].second, "q"), 5.0);
	}

	TEST(FunctionJoinEndToEndRegistration, RegisteringAgainReplacesTheFunction) {
		JoinModel join;
		ASSERT_NO_FATAL_FAILURE(join.registerBlend());
		// One argument has delivered to the first registration; that function and its arguments are removed below.
		ASSERT_TRUE(join.Model.updateVariable("Plant/m/u", realPayload(1.0, 1)).functionCalls.empty());
		for (int round = 0; round < 3; ++round)
			ASSERT_NO_FATAL_FAILURE(join.registerBlend());   // a client that connects again registers again
		// The new function starts without deliveries, and the linked variables feed only its arguments.
		EXPECT_TRUE(join.Model.updateVariable("Plant/m/v", realPayload(2.0, 2)).functionCalls.empty());
		const auto fired = join.Model.updateVariable("Plant/m/u", realPayload(3.0, 3));
		ASSERT_EQ(fired.functionCalls.size(), 1u);
		EXPECT_EQ(fired.functionCalls[0].first, "Plant/m/w/Blend");
		EXPECT_DOUBLE_EQ(parameterOf(fired.functionCalls[0].second, "p"), 3.0);
		EXPECT_DOUBLE_EQ(parameterOf(fired.functionCalls[0].second, "q"), 2.0);
	}

	TEST(SharedModelParser, ModelsBuiltOnSeveralThreadsAreComplete) {
		// All models are parsed by one parser of the process (see DigitalTwinModel.cpp); the builds must not mix.
		JoinModel reference;
		const auto expected = reference.Model.getModelTree().size();
		ASSERT_GT(expected, 0u);
		std::vector<std::size_t> sizes(4, 0);
		std::vector<std::thread> threads;
		for (auto& size : sizes)
			threads.emplace_back([&size] {
				for (int round = 0; round < 3; ++round) {
					JoinModel join;
					size = join.Model.getModelTree().size();
					if (size == 0)
						return;
				}
			});
		for (auto& thread : threads)
			thread.join();
		for (const auto size : sizes)
			EXPECT_EQ(size, expected);
		// The reference model does not depend on the SysML elements of the models that were parsed after it.
		EXPECT_EQ(reference.Model.getModelTree().size(), expected);
		EXPECT_TRUE(reference.Model.updateVariable("Plant/m/u", realPayload(1.0, 1)).functionCalls.empty());
	}

	// ---------------------------------------------------------------------------------------------------------
	// Ownership
	// ---------------------------------------------------------------------------------------------------------

	/// Counts its destructions.
	class CountedElement : public IDigitalTwinElement {
	public:
		explicit CountedElement(int& destroyed) : IDigitalTwinElement("counted"), Destroyed(destroyed) {}
		~CountedElement() override { ++Destroyed; }
	private:
		int& Destroyed;
	};

	TEST(ElementOwner, DestroysWhatItOwnsExactlyOnce) {
		int destroyed = 0;
		{
			ElementOwner owner;
			auto* first = owner.create<CountedElement>(destroyed);
			owner.adopt(std::make_unique<CountedElement>(destroyed));
			EXPECT_EQ(owner.adopt(std::unique_ptr<CountedElement>()), nullptr);
			EXPECT_EQ(owner.size(), 2u);
			owner.destroy(first);
			EXPECT_EQ(destroyed, 1);
			owner.destroy(first);     // not owned any more: ignored
			owner.destroy(nullptr);
			EXPECT_EQ(owner.size(), 1u);
		}
		EXPECT_EQ(destroyed, 2);
	}

	TEST(ElementOwner, ComponentsDoNotDestroyTheVariablesTheyShare) {
		// A measurable without function is shared by the definition and its instances; the owner destroys it once.
		ElementOwner owner;
		auto* definition = owner.create<Component>("Def");
		auto* shared = owner.create<RealVariable>("shared");
		definition->appendMeasurable(shared);
		const auto before = owner.size();
		{
			Component local("Local");   // destroyed here, its children stay
			local.appendMeasurable(shared);
			local.appendComponent(definition);
		}
		auto* instance = definition->instantiate("i", owner);
		EXPECT_EQ(instance->getMeasurable("shared"), shared);
		EXPECT_EQ(owner.size(), before + 1);   // only the instance itself was created
		shared->setValue(1.0);   // still alive
		EXPECT_DOUBLE_EQ(shared->getValue(), 1.0);
	}
}
