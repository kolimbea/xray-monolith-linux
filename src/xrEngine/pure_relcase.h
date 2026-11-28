#ifndef pure_relcaseH
#define pure_relcaseH

class ENGINE_API pure_relcase
{
private:
	int m_ID;
public:
	template <typename class_type>
	pure_relcase(void (xr_stdcall class_type::* function_to_bind)(CObject*))
	{
		R_ASSERT(g_pGameLevel);
		class_type* self = (class_type*)this; // C-style: the base may be private (MSVC accepted static_cast)
		g_pGameLevel->Objects.relcase_register(
			CObjectList::RELCASE_CALLBACK(
				self,
				function_to_bind
			),
			&m_ID
		);
	}

	virtual ~pure_relcase();
};

class ENGINE_API pure_relcase_visual
{
private:
    int m_ID;
public:
    template <typename class_type>
    pure_relcase_visual(void (xr_stdcall class_type::* function_to_bind)(CObject*))
    {
        R_ASSERT(g_pGameLevel);
        class_type* self = (class_type*)this; // C-style: the base may be private (MSVC accepted static_cast)
        g_pGameLevel->Objects.relcase_visual_register(
            CObjectList::RELCASE_CALLBACK(
                self,
                function_to_bind
            ),
            &m_ID
        );
    }

    virtual ~pure_relcase_visual();
};

#endif // pure_relcaseH
