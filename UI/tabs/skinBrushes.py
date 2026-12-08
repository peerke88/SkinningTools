from SkinningTools.Maya import api, interface
from SkinningTools.Maya.interface import getInterfaceDir
from SkinningTools.Maya.tools import shared
from SkinningTools.Maya import api
from SkinningTools.UI.qt_util import *
from SkinningTools.UI.utils import *
from functools import partial
from maya import cmds
from maya import mel
import os

_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_DEBUG = getDebugState()
_CTX = "artUserPaintContext"  # "AverageWghtCtx"
_MAX_INFLUENCES_OPTION = "SkinningTools_SBR_MaxInfluences"


def getBrushMaxInfluences():
    """-1: use active skinCluster limit; 0: unlimited; >0: explicit cap."""
    if cmds.optionVar(exists=_MAX_INFLUENCES_OPTION):
        return max(-1, int(cmds.optionVar(q=_MAX_INFLUENCES_OPTION)))
    return -1


def setBrushMaxInfluences(value):
    value = int(value)
    if value < -1:
        raise ValueError("Brush max influences must be -1, 0 or positive")
    cmds.optionVar(intValue=(_MAX_INFLUENCES_OPTION, value))


class BrushLimitSpin(QSpinBox):
    """Shared preference for the main Vert & Bone and standalone brush UI."""
    def __init__(self, parent=None):
        super(BrushLimitSpin, self).__init__(parent)
        self.setRange(-1, 2147483647)
        self.setSpecialValueText("Auto")
        self.setToolTip("Brush maximum influences: Auto follows the skinCluster's active limit; "
                        "0 = unlimited; positive = explicit cap. Locked influences are always preserved.")
        self.setValue(getBrushMaxInfluences())
        self.valueChanged.connect(setBrushMaxInfluences)

    def showEvent(self, event):
        # Another brush panel may have changed the shared preference.
        blocked = self.blockSignals(True)
        self.setValue(getBrushMaxInfluences())
        self.blockSignals(blocked)
        super(BrushLimitSpin, self).showEvent(event)


def pathToSmoothBrushPlugin():
    version = api.getMayaVersion()
    extension = api.getPluginSuffix()
    return getInterfaceDir() + "/plugin/smoothBrushRodCpp/lib/maya%s/release/smooth_brush_maya%s" % (version, extension)
    # return getInterfaceDir()+"/plugin/smoothBrushRodCpp/lib/maya%s/debug/smooth_brush_maya_debug%s"%(version,extension)


dec_loadSmoothBrush = shared.dec_loadPlugin(pathToSmoothBrushPlugin())


class BrushMode:
    SMOOTH = 0
    RELAX = 1
    UNDEF = 2


def _melQuoted(value):
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def _referenceCommand(flag, skinCluster):
    return mel.eval('SBR_cache_manager -{} {};'.format(flag, _melQuoted(skinCluster)))


def _selectedReferenceAction(flag, *args):
    """Explicit reference management; normal brush activation is automatic."""
    try:
        skinCluster = getSelectedSKinCLuster()
        if not skinCluster:
            cmds.warning("Select a skinned mesh first")
            return
        api.loadPlugin(pathToSmoothBrushPlugin())
        return _referenceCommand(flag, skinCluster)
    except RuntimeError as exc:
        cmds.warning("SBR: {} failed: {}".format(flag, exc))


def _showBrushReferenceMenu(button, menu, point):
    menu.exec_(button.mapToGlobal(point))


def installBrushReferenceMenu(button):
    """Append reference actions to addChecks' menu, or create a standalone menu.

    Reuse the existing checkable QActions and popup handler so saved check
    values, translation, favourite editing and signal routing remain intact.
    QAction exposes associatedObjects in Qt6 and associatedWidgets in Qt4/5.
    """
    existing = getattr(button, "_sbrReferenceMenu", None)
    if existing is not None:
        return existing

    checks = getattr(button, "getNameInfo", {})
    if checks:
        action = checks["relax"]
        associated = (action.associatedObjects() if hasattr(action, "associatedObjects")
                      else action.associatedWidgets())
        menu = next((obj for obj in associated if isinstance(obj, QMenu)
                     and all(item in obj.actions() for item in checks.values())), None)
        if menu is None:
            raise RuntimeError("SBR: existing brush options menu not found")
        menu.addSeparator()
    else:
        menu = QMenu(button)
        button.setContextMenuPolicy(Qt.CustomContextMenu)
        button.customContextMenuRequested.connect(partial(_showBrushReferenceMenu, button, menu))

    for label, flag, tip in (
        ("Rebuild Reference", "buildAutomatic",
         "Reconstruct from skinCluster binding data; discard any manual override."),
        ("Capture Current Pose", "captureReference",
         "Optional manual override: use the selected skinCluster's current pose as reference."),
        ("Clear Cache", "removeCache",
         "Release the selected skinCluster's runtime cache; rebuild automatically on next use."),
    ):
        action = menu.addAction(label)
        action.setToolTip(tip)
        action.setStatusTip(tip)
        action.triggered.connect(partial(_selectedReferenceAction, flag))

    button._sbrReferenceMenu = menu
    return menu


def buildSmoothBrushCommand(context, skinClusterName, radiusExtraLinks, brushMode):
    cmd = "SBR_brush "
    if brushMode == BrushMode.SMOOTH:
        cmd += "-smooth " + _melQuoted(skinClusterName) + " "
    else:
        cmd += "-relaxation " + _melQuoted(skinClusterName) + " "

    cmd += "-brushContext " + _melQuoted(context) + " "
    cmd += "-maxInfluences {} ".format(getBrushMaxInfluences())
    if radiusExtraLinks > 0.0:
        cmd += "-enableExtraLinks " + str(radiusExtraLinks) + " "

    # the flag -brushMask must be last
    # (arguments will be defined when called back from artUserPaintCtx)
    cmd += "-brushMask "
    return cmd


def getSelectedSKinCLuster():
    shapes = api.selectedSkinnedShapes()
    if len(shapes) < 1:
        return ""
    dag = shared.getDagpath(shapes[0])
    skinCluster = shared.skinCluster(dag.fullPathName(), silent=True)
    return skinCluster


def updateBrushCommand(context, skinCluster, radiusExtraLinks, brushMode):
    if not skinCluster or not cmds.artUserPaintCtx(context, query=True, exists=True):
        return
    brushCommand = buildSmoothBrushCommand(context,
                                           skinCluster,
                                           radiusExtraLinks,
                                           brushMode)

    cmds.artUserPaintCtx(context, edit=True, setArrayValueCommand=brushCommand)


'''
@param radiusExtraLinks: if 0.0 disabled
'''


@shared.dec_repeat
@dec_loadSmoothBrush
def rodPaintSmoothBrush(radiusExtraLinks=0.0, brushMode=BrushMode.SMOOTH):
    _brush_init = "rodSmoothBrushInit"

    skinCluster = getSelectedSKinCLuster()
    if not skinCluster:
        cmds.warning("Select a skinned mesh first")
        return

    # Prepare the reference before entering the paint context. Existing manual
    # captures are respected. The native command also lazily initializes/rebuilds
    # on a stroke so MEL callers and changes during painting are supported.
    try:
        referenceMode = _referenceCommand('ensureReference', skinCluster)
    except RuntimeError as exc:
        cmds.warning("SBR: cannot initialize automatic reference. {}. "
                     "Right-click the brush for Rebuild Reference or Capture Current Pose "
                     "(manual override).".format(exc))
        return
    if referenceMode not in ('automatic', 'manual'):
        cmds.warning("SBR: reference initialization did not return a valid cache")
        return

    mel.eval("global proc rodSmoothBrushInit(string $name){ return; }")

    if not cmds.artUserPaintCtx(_CTX, query=True, exists=True):
        cmds.artUserPaintCtx(_CTX)

    cmds.artUserPaintCtx(_CTX, edit=True, ic=_brush_init,
                         # svc=_brush_update,
                         whichTool="userPaint", fullpaths=True,
                         outwhilepaint=True, brushfeedback=False, selectedattroper="additive",
                         fc="", gvc="", gsc="", gac="", tcc="")

    updateBrushCommand(_CTX, skinCluster, radiusExtraLinks, brushMode)

    cmds.setToolTo(_CTX)


class SkinBrushes(QWidget):

    def __init__(self, parent=None):
        super(SkinBrushes, self).__init__(parent)
        self.setLayout(nullVBoxLayout())

        self.__IS = 40

        self.__addBrushFunc()

    def __addBrushFunc(self):

        mainVertLayout = nullVBoxLayout()
        # mainVertLayout.setMargin(5)
        self.layout().addLayout(mainVertLayout)

        def _svgPath(svg):
            return os.path.join(_DIR, "Icons/%s.svg" % svg)

        # Radio buttons: Smooth|Relax
        hLayoutBrushType = nullHBoxLayout()
        self.smoothBrush_radio = QRadioButton("Smooth", self)
        self.relaxBrush_radio = QRadioButton("Relax", self)
        self.smoothBrush_radio.setChecked(True)
        self.smoothBrush_radio.clicked.connect(self.changeBrushType)
        self.relaxBrush_radio.clicked.connect(self.changeBrushType)
        hLayoutBrushType.addWidget(self.smoothBrush_radio)
        hLayoutBrushType.addWidget(self.relaxBrush_radio)
        mainVertLayout.addLayout(hLayoutBrushType)

        # Automatic reference initialization on activation. Optional reference
        # management lives in the brush's context menu, not the primary layout.
        hLayoutButtons = nullVBoxLayout()
        smthBrs_Btn = svgButton("Toggle Brush", _svgPath("brush"), size=self.__IS)
        smthBrs_Btn.clicked.connect(self.toggleBrushButton)
        installBrushReferenceMenu(smthBrs_Btn)
        hLayoutButtons.addWidget(smthBrs_Btn)
        mainVertLayout.addLayout(hLayoutButtons)

        # Parameters
        hLayoutParameters = nullHBoxLayout()
        self.volume_chckBx = QCheckBox("Volume", self)
        self.radius_dSpinBx = QDoubleSpinBox(self)
        self.radius_dSpinBx.setMinimum(0.0)
        self.radius_dSpinBx.setSingleStep(0.1)
        self.radius_dSpinBx.valueChanged.connect(self.radiusValueChanged)
        self.volume_chckBx.stateChanged.connect(self.radiusValueChanged)
        self.radius_dSpinBx.setEnabled(False)
        self.volume_chckBx.toggled.connect(self.radius_dSpinBx.setEnabled)
        self.maxInfluences_spin = BrushLimitSpin(self)
        self.maxInfluences_spin.valueChanged.connect(self.radiusValueChanged)
        hLayoutParameters.addWidget(self.volume_chckBx)
        hLayoutParameters.addWidget(self.radius_dSpinBx)
        hLayoutParameters.addWidget(QLabel("Max", self))
        hLayoutParameters.addWidget(self.maxInfluences_spin)
        hLayoutParameters.addItem(QSpacerItem(2, 4, QSizePolicy.Expanding, QSizePolicy.Minimum))
        mainVertLayout.addLayout(hLayoutParameters)

        self.layout().addItem(QSpacerItem(2, 2, QSizePolicy.Minimum, QSizePolicy.Expanding))

        if False:  # _DEBUG:
            for chk in [smthBrs_Btn]:
                chk.setStyleSheet("background-color: red")

    def getRadius(self):
        radius = 0.0
        if self.volume_chckBx.isChecked():
            radius = self.radius_dSpinBx.value()
        return radius

    def getBrushMode(self):
        if self.smoothBrush_radio.isChecked():
            return BrushMode.SMOOTH
        elif self.relaxBrush_radio.isChecked():
            return BrushMode.RELAX
        else:
            return BrushMode.UNDEF

    def updateBrush(self):
        skinCluster = getSelectedSKinCLuster()
        if skinCluster:
            updateBrushCommand(_CTX, skinCluster, self.getRadius(), self.getBrushMode())

    # -- buttons with extra functionality
    @dec_loadSmoothBrush
    def toggleBrushButton(self):
        rodPaintSmoothBrush(self.getRadius(), self.getBrushMode())

    def radiusValueChanged(self, value):
        self.updateBrush()

    def changeBrushType(self):
        self.updateBrush()
