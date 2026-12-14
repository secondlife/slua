default
{
    link_message(integer sender, integer num, string str, key id)
    {
        llOwnerSay("keyed:" + (string)sender + ":" + (string)(llGetListEntryType([id], 0) == TYPE_KEY) + ":" + (string)id);
    }
}
