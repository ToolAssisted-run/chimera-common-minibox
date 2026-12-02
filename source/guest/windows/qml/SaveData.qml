import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

/* Export Save Data, the miniBox kit's (waterbox_windows.h, kit.savedata): the
 * save files the machine holds now, and Export..., which asks Chimera's own
 * dialog for the file to write: a zip of them, one file too, which a project's
 * save data slot takes back (Chimera issue 716). */
Item {
	implicitWidth: 440
	implicitHeight: 260

	ColumnLayout {
		anchors.fill: parent
		anchors.margins: 10
		spacing: 8

		Label {
			Layout.fillWidth: true
			wrapMode: Text.Wrap
			text: core.count > 0 ? texts["kit.savedata.files"] : texts["kit.savedata.none"]
		}
		ScrollView {
			Layout.fillWidth: true
			Layout.fillHeight: true
			clip: true
			Label { objectName: "files"; text: core.files; font.family: "monospace" }
		}
		RowLayout {
			Layout.fillWidth: true
			spacing: 8
			Button {
				objectName: "export"
				text: texts["kit.savedata.export"]
				enabled: core.count > 0
				onClicked: files.choose("export", "write", texts["kit.savedata.title"],
					[texts["kit.savedata.filter_zip"], texts["kit.common.all_files"]],
					core.suggested)
			}
			Label {
				objectName: "written"
				Layout.fillWidth: true
				elide: Text.ElideMiddle
				text: core.last !== "" ? texts["kit.savedata.written"].replace("%1", core.last) : ""
			}
		}
		Label {
			objectName: "error"
			Layout.fillWidth: true
			wrapMode: Text.Wrap
			visible: core.coreError !== ""
			text: core.coreError
			color: "#c0392b"
		}
	}
}
