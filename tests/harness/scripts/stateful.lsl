default
{
    state_entry()
    {
        llOwnerSay("entry:default");
    }

    link_message(integer sender, integer num, string str, key id)
    {
        llOwnerSay("default:" + (string)num);
        if (num == 1)
            state other;
    }

    state_exit()
    {
        llOwnerSay("exit:default");
    }
}

state other
{
    state_entry()
    {
        llOwnerSay("entry:other");
    }

    link_message(integer sender, integer num, string str, key id)
    {
        llOwnerSay("other:" + (string)num);
    }
}
