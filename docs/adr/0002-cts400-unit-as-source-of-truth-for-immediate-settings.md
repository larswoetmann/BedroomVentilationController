# CTS400 unit as source of truth for immediate settings

Supersedes the immediate-settings part of [0001](0001-cts400-mode-and-immediate-settings.md).

Immediate CTS400 Settings are no longer stored in the Ventilation Configuration. The Local Control Page reads every Validated CTS400 Setting live from the Nilan CTS400 Unit and writes only changed values back. The SD-card copy was never re-applied, so it could only drift from what the unit actually held. Without that copy, change history exists only in the notification emails sent after each update.

Operating-Mode CTS400 Settings stay in the Ventilation Configuration, and the schedule remains their source of truth. They can be written live as Temporary CTS400 Edits, which the schedule deliberately overwrites at the next mode start or Night-Temperature Reduction change. The controller enforces no min/max limits beyond the protocol's integer format, because no documented source backs the earlier limits; the unit's own accept/reject reply is the check.
