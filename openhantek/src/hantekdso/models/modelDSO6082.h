// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "dsomodel.h"

class HantekDsoControl;
using namespace Hantek;


// Hantek DSO-6082BE, runs with the stock Hantek firmware (bulk command protocol)
struct ModelDSO6082BE : public DSOModel {
    static const int ID = 0x6082;
    ModelDSO6082BE();
    void applyRequirements( HantekDsoControl *dsoControl ) const override;
};
