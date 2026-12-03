//
// Created by Moritz Herzog on 23.05.24.
//

// You may need to build the project (run Qt uic code generator) to get "ui_DigitalTwinTabWidget.h" resolved
#include "DigitalTwinTabWidget.h"
#include "TabContentWidget.h"
#include "../TreeViewModels/VariableViewModel.h"
#include "ui_DigitalTwinTabWidget.h"
#include "../TreeViewModels/VariableViewModelItem.h"

#include <Model/DigitalTwinModel.h>
#include <QString>

namespace DigitalTwin::Client {

    DigitalTwinTabWidget::DigitalTwinTabWidget(Model::DigitalTwinModel* model, VariableHistory* history, QWidget *parent) :
            QWidget(parent),
            ui(new Ui::DigitalTwinTabWidget),
            Model(model),
            History(history),
            VariableModel(new VariableViewModel()) {
        ui->setupUi(this);
        makeConnections();
        ui->VariableListView->setModel(VariableModel);
        generateModel();
    }

    DigitalTwinTabWidget::~DigitalTwinTabWidget() {
        // The content widgets are children of the stacked widget and are deleted with it.
        delete ui;
        TabContents.clear();
    }

    void DigitalTwinTabWidget::makeConnections() {
        connect(ui->VariableListView, SIGNAL(clicked(QModelIndex)), this, SLOT(onVariableClicked(QModelIndex)));
    }

    void DigitalTwinTabWidget::generateModel() {
        VariableModel->setDigitalTwinModel(Model);
        ui->VariableListView->expandAll();

        // Remove the pages of the designer, the content widgets are added when a variable is clicked.
        while(ui->VariableStackedWidget->count() > 0) {
            auto placeholder = ui->VariableStackedWidget->widget(0);
            ui->VariableStackedWidget->removeWidget(placeholder);
            delete placeholder;
        }

        // Only these paths have a state, see walkModelTree. The tree is built once, the model does not change.
        for(const auto& element : Model->getModelTree())
            if(element.valueType.has_value())
                VariableTypes.emplace(element.path, std::make_pair(*element.valueType, element.kind));
    }

    void DigitalTwinTabWidget::onVariableClicked(const QModelIndex &index) {
        const auto item = VariableModel->getItemFromIndex(index);
        if(item == nullptr)
            return;
        // Packages, components, groups and the variables without a state (in the definitions) show nothing.
        const auto path = item->variablePath();
        if(!path.has_value())
            return;
        const auto type = VariableTypes.find(*path);
        if(type == VariableTypes.end())
            return;

        auto content = TabContents.find(*path);
        if(content == TabContents.end()) {
            auto variableWidget = new TabContentWidget(History, QString::fromStdString(*path), type->second.first, type->second.second, ui->VariableStackedWidget);
            ui->VariableStackedWidget->addWidget(variableWidget);
            content = TabContents.emplace(*path, variableWidget).first;
        }
        ui->VariableStackedWidget->setCurrentWidget(content->second);
    }
}
