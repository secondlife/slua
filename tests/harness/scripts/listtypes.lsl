default
{
    link_message(integer sender, integer num, string str, key id)
    {
        list details = llGetObjectDetails(id, [num, 2.5]);
        integer i;
        string types;
        for (i = 0; i < llGetListLength(details); ++i)
        {
            types += ":" + (string)llGetListEntryType(details, i);
        }
        llOwnerSay("types" + types);
    }
}
