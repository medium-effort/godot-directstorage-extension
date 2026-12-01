# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

extends CanvasLayer

## Opt-in runtime HUD. Instance the companion scene into a game scene to use it.
## The 1 second Timer is deliberate: a per-frame refresh would add measurable
## overhead to frame-time telemetry and log spam to editor-hosted tests.

@onready var _body_label: RichTextLabel = %BodyLabel
@onready var _refresh_timer: Timer = $RefreshTimer


func _ready() -> void:
	_refresh_timer.timeout.connect(_refresh)
	_refresh()


func _refresh() -> void:
	_body_label.text = DSDiagnosticsSnapshot.build_report(self)
