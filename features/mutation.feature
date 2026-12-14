Feature: Physical deletion and format-aware archive editing

  @EDIT-001
  Scenario: Deleting the selected winner reveals the next physical copy
    Given "patch" wins "a" over "base"
    When I delete the selected patch copy and complete commitment
    Then "base" becomes visible as "a"
    And only the selected physical copy has been deleted
    And lookup no longer selects the deleted copy

  @EDIT-002
  Scenario: Deleting one colliding archive record reveals the next record
    Given one archive contains "A" as record 1 and "a" as record 2
    When I select and delete record 2
    Then record 1 becomes the selected copy of "a"
    And no public cursor exposes both records

  @EDIT-003
  Scenario Outline: Explicit source deletion removes its backing data
    Given an open detached <kind> source with no active transfers
    When I explicitly delete that source
    Then its <data> is removed
    And retained metadata handles become stale for content access
    Examples:
      | kind    | data                         |
      | archive | archive file                 |
      | loose   | directory and its descendants |

  @EDIT-004
  Scenario: HOGG edits use recoverable mutation facilities
    Given a writable HOGG contains an old selected copy
    When I replace it with complete validated content
    Then payload preparation precedes the journal commitment
    And the intended record is updated through HOGG mutation facilities
    And unrelated records and their metadata are preserved

  @EDIT-005 @linux
  Scenario: HOGG failure after journal commitment requires recovery
    Given a HOGG replacement has a durably committed journal frame
    When applying that frame fails
    Then the call returns recovery-required and records the cause
    And new content access is blocked until recovery completes
    When I recover the source
    Then the committed frame is replayed idempotently
    And the tree publishes the recovered state before its callbacks

  @EDIT-006
  Scenario: A read-only HOGG open reports pending recovery
    Given a HOGG has a valid committed but unapplied journal frame
    When I open it for reading without recovery permission
    Then the result is recovery-required with no usable source output

  @EDIT-007
  Scenario Outline: PIGG edits validate a clone before replacement
    Given a PIGG has colliding records and opaque unaffected metadata
    When I request a complete <edit>
    Then a clone contains the intended additions, replacements, or exclusions
    And unaffected records, payload representations, and metadata survive
    And the clone is fully validated before it replaces the original
    Examples:
      | edit        |
      | addition    |
      | replacement |
      | deletion    |

  @EDIT-008
  Scenario: A failed clone validation leaves the original PIGG unchanged
    Given a PIGG edit has constructed a clone
    When clone validation detects an invalid record or checksum
    Then the call fails before publication
    And the original archive is byte-for-byte unchanged
    And cleanup removes the unpublished clone

  @EDIT-009 @linux
  Scenario: Failure after native replacement reports commitment honestly
    Given a validated clone has replaced its native archive path
    When a subsequent durability or cleanup operation fails
    Then the call returns committed with the failure in error.cause
    And it does not claim that the old archive was preserved

  @EDIT-010
  Scenario: A concurrent external edit is not silently overwritten
    Given an import captured the destination generation
    When an uncoordinated external tool changes that destination
    And the change is detected before commitment
    Then the import fails as stale or retryable
    And the external edit remains published after reconciliation

  @EDIT-011
  Scenario: Rejected HOGG writes preserve an unrelated reader
    Given a HOGG reader is open on an unchanged entry
    When a conflicting mutation is rejected as busy
    Then the archive bytes remain unchanged
    And the reader remains usable
    And releasing the conflicting writer lease permits another write
    And no explicit rescan is required

  @EDIT-012
  Scenario: HOGG readers coexist with unrelated mutations
    Given a reader has selected one HOGG entry
    When unrelated entries are added and archive tables grow
    Then the reader can still read and seek its original entry
    When its selected entry is replaced
    Then the reader reports stale without selecting the new entry

  @EDIT-013
  Scenario: Only one writable HOGG source owns the archive
    Given a writable HOGG source retains its OS lease
    When another context or process requests writable access
    Then that open returns busy without modifying the archive
    And final reference release permits a subsequent writable open

  @EDIT-014
  Scenario: Metadata edits preserve encoded content
    Given a writable captured archive entry with a cached header
    When I change only its timestamp and later clear its header
    Then its encoding, payload bytes and checksum remain unchanged
    And each successful change invalidates the old captured generation
    And a HOGG timestamp change does not grow its payload

  @EDIT-015
  Scenario: Recovery serializes with individual HOGG reader operations
    Given a retained HOGG reader and an externally committed journal
    When I recover the archive with no staged writer
    Then recovery completes while the reader handle remains open
    And the old reader reports stale for the externally changed archive

  @EDIT-016
  Scenario: Apply a prepared donor HOGG as one batch
    Given a destination HOGG and a donor with prepared stored entries
    When I apply the donor addition, replacement and removal as one batch
    Then reopening the destination shows the exact donor bytes and headers
    And the batch removes the old entry and preserves the unrelated entry

  @EDIT-017
  Scenario: Check damage and salvage the remaining entries
    Given a HOGG has a damaged named payload beside two sound entries
    When I check the damaged HOGG
    Then the check identifies the damaged named entry
    When I salvage verified entries to a separate HOGG
    Then the output contains both sound entries
    And the damaged original remains byte for byte intact

  @EDIT-018
  Scenario: Apply a durable HOGG edit after reopening
    Given a HOGG update has been durably prepared
    When I reopen the HOGG being updated for reading
    Then its original entry is still visible
    When I apply the prepared update from a new context
    Then the replacement is visible and the prepare record is retired

  @EDIT-019
  Scenario: Resume the durable part of an interrupted HOGG replacement
    Given a HOGG replacement has only a durable partial payload
    When I reopen the HOGG being updated for reading
    Then its original entry is still visible
    When I resume the partial replacement and prepare it
    And I apply the prepared update from a new context
    Then the replacement is visible and the prepare record is retired

  @EDIT-020
  Scenario: Resume and publish a named HOGG batch with deferred headers
    Given a named HOGG transaction has checkpointed one complete and one partial payload
    Then the transaction reports its durable staging progress
    When I reopen the HOGG being updated for reading
    Then its original entry is still visible
    When I resume the named transaction and read its staged payloads before preparing it
    Then the named transaction is prepared
    When I reopen the HOGG being updated for reading
    Then its original entry is still visible
    When I apply the named transaction from a new context
    Then the replacement is visible and the prepare record is retired
    And the named batch addition, removal and cached headers are visible

  @EDIT-021
  Scenario: Restore a retained HOGG view after reopening
    Given I have removed an archived entry while retaining its prior view
    When I prepare the prior HOGG view
    Then I can read the removed entry through the unpublished HOGG view
    When I reopen the HOGG being updated for reading
    And I apply the prepared update from a new context
    Then its original entry is still visible
