default
{
    link_message(integer sender, integer num, string str, key id)
    {
        llOwnerSay("owner:" + (string)llGetOwner());
        llOwnerSay("prims:" + (string)(llGetNumberOfPrims() + 1));
        llOwnerSay("link_name:" + llGetLinkName(num));
    }
}
