// Stops, starts and resets the script named by a link message's string, or
// sends the string on to the linkset
default
{
    state_entry()
    {
        llOwnerSay("boss:entry");
    }

    link_message(integer sender, integer num, string str, key id)
    {
        if (num == 20)
            llSetScriptState(str, FALSE);
        else if (num == 21)
            llSetScriptState(str, TRUE);
        else if (num == 22)
            llResetOtherScript(str);
        else if (num == 23)
            llOwnerSay("state:" + (string)llGetScriptState(str));
        else if (num == 24)
            llMessageLinked(LINK_SET, 7, str, "not-a-key");
    }
}
