// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT License. See LICENSE in the project root for license information.

#pragma once

#include "pch.h"
#include "common.h"
#include "GlobalDependencyProperty.h"
#include "CppWinRTHelpers.h"

#include <optional>

// Tooltip plumbing for the cell realization path. Kept out of TableView so the helpers stay element
// operations with no control state, next to TableViewAutomationHelpers.h / TableViewGroupingHelpers.h.
namespace TableViewDetails
{
    // Everything the control needs to know about the tooltip it put on an element: the object it
    // attached, and the exact HelpText it published for it. Both facts have to be recorded rather
    // than re-derived -- the published text is not always the tooltip's content (an app can supply
    // its own accessible text for non-string content), so deriving it would strand stale HelpText
    // on a recycled cell.
    struct CellToolTipRecord : winrt::implements<CellToolTipRecord, winrt::IInspectable>
    {
        winrt::ToolTip ToolTip{ nullptr };
        winrt::hstring PublishedHelpText{};
    };

    // Deliberately not in the IDL, so an app cannot reach or overwrite the record -- unlike the
    // ToolTip's public Tag, which an app can reach through ToolTipService::GetToolTip.
    //
    // GlobalDependencyProperty rather than a winrt::DependencyProperty static: it must not run a
    // destructor at DLL unload, and it has to be re-registerable after ClearProperties.
    inline GlobalDependencyProperty s_cellToolTipRecordProperty{ nullptr };

    inline winrt::DependencyProperty EnsureCellToolTipRecordProperty()
    {
        if (!s_cellToolTipRecordProperty)
        {
            s_cellToolTipRecordProperty = InitializeDependencyProperty(
                L"TableViewCellToolTipRecord",
                winrt::name_of<winrt::IInspectable>(),
                winrt::name_of<winrt::TableView>(),
                true /* isAttached */,
                nullptr /* defaultValue */,
                nullptr /* propertyChangedCallback */);
        }

        return s_cellToolTipRecordProperty;
    }

    // Paired with EnsureCellToolTipRecordProperty, and called from the same teardown as the
    // generated TableViewProperties::ClearProperties so a XAML re-init re-registers against the new
    // core rather than handing out a registration from the dead one.
    inline void ClearCellToolTipProperties()
    {
        s_cellToolTipRecordProperty = nullptr;
    }

    inline winrt::com_ptr<CellToolTipRecord> GetRecord(const winrt::FrameworkElement& element)
    {
        if (!element || !s_cellToolTipRecordProperty)
        {
            return nullptr;
        }

        return element.GetValue(s_cellToolTipRecordProperty).try_as<CellToolTipRecord>();
    }

    inline void ForgetRecord(const winrt::FrameworkElement& element)
    {
        if (s_cellToolTipRecordProperty)
        {
            element.ClearValue(s_cellToolTipRecordProperty);
        }
    }

    inline std::optional<winrt::hstring> TryGetString(const winrt::IInspectable& value)
    {
        if (auto const propertyValue = value ? value.try_as<winrt::IPropertyValue>() : nullptr;
            propertyValue && propertyValue.Type() == winrt::PropertyType::String)
        {
            return propertyValue.GetString();
        }

        return std::nullopt;
    }

    // Retracts the HelpText this control published for the element, if it is still the value there.
    inline void RetractPublishedHelpText(const winrt::FrameworkElement& element, CellToolTipRecord& record)
    {
        if (!record.PublishedHelpText.empty() &&
            winrt::AutomationProperties::GetHelpText(element) == record.PublishedHelpText)
        {
            winrt::AutomationProperties::SetHelpText(element, winrt::hstring{});
        }

        record.PublishedHelpText = {};
    }

    // Retracts the tooltip this control put on the element. The ToolTip object stays attached and is
    // neutralized rather than detached, so a recycled cell reuses it instead of allocating a fresh
    // Control per cell per scroll -- matching TabViewItem and NavigationViewItem.
    inline void ClearOwnedToolTip(const winrt::FrameworkElement& element)
    {
        auto const record = GetRecord(element);
        if (!record)
        {
            return;
        }

        RetractPublishedHelpText(element, *record);

        // Still ours only if the object we recorded is the one currently attached; otherwise the app
        // replaced or removed it and we must not touch what is there now.
        if (record->ToolTip && record->ToolTip == winrt::ToolTipService::GetToolTip(element).try_as<winrt::ToolTip>())
        {
            // Disable before dropping the content: clearing the content of a tooltip that is
            // currently open removes a live popup's child, which is the shape behind the reentrant
            // CPopup::RemoveChild teardown crash.
            record->ToolTip.IsEnabled(false);
            if (record->ToolTip.IsOpen())
            {
                record->ToolTip.IsOpen(false);
            }
            record->ToolTip.Content(nullptr);
        }
        else
        {
            ForgetRecord(element);
        }
    }

    // Applies app-supplied tooltip content to a control-created cell wrapper, and returns whether the
    // element is left carrying a control-owned tooltip. Never touches a tooltip the app set itself.
    //
    // `existingUiaText` is what the element already reports to UIA; `helpTextOverride` is the app's
    // accessible text for content UIA cannot read. The resulting text is published as HelpText unless
    // the element already reports it, so assistive technology gets the information exactly once.
    inline bool SetOwnedToolTip(
        const winrt::FrameworkElement& element,
        const winrt::IInspectable& content,
        const winrt::hstring& existingUiaText,
        const winrt::hstring& helpTextOverride,
        winrt::PlacementMode placement)
    {
        if (!element)
        {
            return false;
        }

        auto record = GetRecord(element);
        auto const existing = winrt::ToolTipService::GetToolTip(element).try_as<winrt::ToolTip>();
        auto const owned = (record && record->ToolTip && record->ToolTip == existing) ? record->ToolTip : nullptr;

        // The app set or replaced the tooltip on this element: retract what we published and stop
        // treating the element as ours.
        if (existing && !owned)
        {
            if (record)
            {
                RetractPublishedHelpText(element, *record);
                ForgetRecord(element);
            }
            return false;
        }

        auto const text = TryGetString(content);
        // An empty string is never content -- it would pop an empty tooltip.
        if (!content || (text && text->empty()))
        {
            ClearOwnedToolTip(element);
            return false;
        }

        EnsureCellToolTipRecordProperty();
        if (!record)
        {
            record = winrt::make_self<CellToolTipRecord>();
            element.SetValue(s_cellToolTipRecordProperty, *record);
        }

        // Retract the previous pairing before the content changes, or HelpText published for the
        // previous item would outlive it.
        RetractPublishedHelpText(element, *record);

        if (owned)
        {
            // Neutralize first so a throwing assignment cannot leave the previous item's content
            // enabled on a recycled cell, and so the content is never swapped under an open popup.
            owned.IsEnabled(false);
            if (owned.IsOpen())
            {
                owned.IsOpen(false);
            }
            owned.Content(nullptr);
            owned.Content(content);
            owned.Placement(placement);
            owned.IsEnabled(true);
        }
        else
        {
            winrt::ToolTip toolTip;
            toolTip.Content(content);
            toolTip.Placement(placement);

            // Record before attaching. The other order leaves an attached tooltip with no record if
            // the write throws, which the next pass would read as app-set and never clear; this way a
            // throw leaves a record for a tooltip that is not attached, which reads as "not ours".
            record->ToolTip = toolTip;
            winrt::ToolTipService::SetToolTip(element, toolTip);
        }

        // Publish the accessible text unless the element already reports it, so Narrator does not read
        // the same string twice. Only text this control published is ever overwritten.
        auto const helpText = !helpTextOverride.empty() ? helpTextOverride : (text ? *text : winrt::hstring{});
        if (!helpText.empty() && helpText != existingUiaText)
        {
            auto const current = winrt::AutomationProperties::GetHelpText(element);
            if (current.empty())
            {
                winrt::AutomationProperties::SetHelpText(element, helpText);
                record->PublishedHelpText = helpText;
            }
        }

        return true;
    }
}
