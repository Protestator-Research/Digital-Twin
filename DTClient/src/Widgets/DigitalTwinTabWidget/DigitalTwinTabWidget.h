//
// Created by Moritz Herzog on 23.05.24.
//

#ifndef DIGITALTWIN_DIGITALTWINTABWIDGET_H
#define DIGITALTWIN_DIGITALTWINTABWIDGET_H

#include <map>
#include <string>
#include <utility>

#include <QWidget>

#include <Model/State/StateTypes.h>

namespace DigitalTwin::Client {
    namespace Ui {
        class DigitalTwinTabWidget;
    }
    class VariableViewModel;
    class TabContentWidget;
    class VariableHistory;
}

namespace DigitalTwin::Model{
    class DigitalTwinModel;
}

namespace DigitalTwin::Client {

    class DigitalTwinTabWidget : public QWidget {
    Q_OBJECT

    public:
        /**
         * @param history The recorded values of the twin, must outlive this widget.
         */
        DigitalTwinTabWidget(Model::DigitalTwinModel* model, VariableHistory* history, QWidget *parent = nullptr);

        virtual ~DigitalTwinTabWidget() override;

    private:
        void makeConnections();

        void generateModel();

        Ui::DigitalTwinTabWidget *ui;
        Model::DigitalTwinModel* Model;
        VariableHistory* History;
        VariableViewModel* VariableModel;
        // Value type and kind of every variable of the twin, by path relative to the twin; built once from the model tree.
        std::map<std::string, std::pair<DigitalTwin::Model::ValueType, DigitalTwin::Model::ElementKind>> VariableTypes;
        // One content widget per variable path, children of the stacked widget.
        std::map<std::string, TabContentWidget*> TabContents;

    private slots:
        void onVariableClicked(const QModelIndex & index);
    };
}

#endif //DIGITALTWIN_DIGITALTWINTABWIDGET_H
